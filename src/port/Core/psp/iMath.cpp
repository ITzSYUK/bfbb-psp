#include "iMath.h"
#include "iMath3.h"
#include "xMath.h"
#include "xMath2.h"
#include "xMathInlines.h"

#include <math.h>
#include <string.h>

namespace std
{
__attribute__((weak)) float floorf(float x) { return ::floorf(x); }
__attribute__((weak)) float ceilf(float x) { return ::ceilf(x); }
__attribute__((weak)) float asinf(float x) { return ::asinf(x); }
__attribute__((weak)) float acosf(float x) { return ::acosf(x); }
__attribute__((weak)) float expf(float x) { return ::expf(x); }
__attribute__((weak)) float atanf(float x) { return ::atanf(x); }
__attribute__((weak)) float atan2f(float y, float x) { return ::atan2f(y, x); }
__attribute__((weak)) float fmodf(float x, float y) { return ::fmodf(x, y); }
__attribute__((weak)) float logf(float x) { return ::logf(x); }
} // namespace std

F32 isin(F32 x) { return sinf(x); }
F32 icos(F32 x) { return cosf(x); }
F32 itan(F32 x) { return tanf(x); }

void iMath3Init() {}

void iBoxInitBoundVec(xBox* b, const xVec3* v)
{
    if (!b || !v) return;
    b->lower = *v;
    b->upper = *v;
}

void iBoxBoundVec(xBox* o, const xBox* b, const xVec3* v)
{
    if (!o || !b || !v) return;
    o->lower.x = (v->x < b->lower.x) ? v->x : b->lower.x;
    o->lower.y = (v->y < b->lower.y) ? v->y : b->lower.y;
    o->lower.z = (v->z < b->lower.z) ? v->z : b->lower.z;
    o->upper.x = (v->x > b->upper.x) ? v->x : b->upper.x;
    o->upper.y = (v->y > b->upper.y) ? v->y : b->upper.y;
    o->upper.z = (v->z > b->upper.z) ? v->z : b->upper.z;
}

void iSphereInitBoundVec(xSphere* s, const xVec3* v)
{
    if (!s || !v) return;
    s->center = *v;
    s->r = 0.00001f;
}

void iSphereBoundVec(xSphere* o, const xSphere* s, const xVec3* v)
{
    if (!o || !s || !v) return;
    xIsect isx;
    iSphereIsectVec(s, v, &isx);
    if (isx.penned <= 0.0f)
    {
        if (o != s) *o = *s;
        return;
    }

    xSphere tmp;
    F32 scale = (isx.dist > 1e-6f) ? ((isx.dist - s->r) / (2.0f * isx.dist)) : 0.0f;
    tmp.center.x = s->center.x + isx.norm.x * scale;
    tmp.center.y = s->center.y + isx.norm.y * scale;
    tmp.center.z = s->center.z + isx.norm.z * scale;
    tmp.r = 0.5f * (isx.dist + s->r);
    *o = tmp;
}

void iSphereIsectVec(const xSphere* s, const xVec3* v, xIsect* isx)
{
    if (!s || !v || !isx) return;
    xVec3Sub(&isx->norm, v, &s->center);
    isx->dist = xVec3Length(&isx->norm);
    isx->penned = isx->dist - s->r;
}

void iSphereIsectRay(const xSphere* s, const xRay3* r, xIsect* isx)
{
    if (!s || !r || !isx) return;
    F32 min_t = (r->flags & 0x400) ? r->min_t : 0.0f;
    F32 max_t = (r->flags & 0x800) ? r->max_t : 1.0f;

    xVec3Sub(&isx->norm, &r->origin, &s->center);
    F32 max_d = fabsf(isx->norm.x);
    if (fabsf(isx->norm.y) > max_d) max_d = fabsf(isx->norm.y);
    if (fabsf(isx->norm.z) > max_d) max_d = fabsf(isx->norm.z);
    if (!(max_d <= 1e16f) && s->r < 1e16f)
    {
        isx->penned = 1.0f;
        isx->contained = 1.0f;
        return;
    }

    F32 t_in = 0.0f;
    F32 t_out = 0.0f;
    U32 num = xMathSolveQuadratic(
        xVec3Dot(&r->dir, &r->dir),
        2.0f * xVec3Dot(&isx->norm, &r->dir),
        xVec3Dot(&isx->norm, &isx->norm) - s->r * s->r,
        &t_in, &t_out);

    if (num == 0)
    {
        isx->penned = 1.0f;
        isx->contained = 1.0f;
    }
    else if (num == 1)
    {
        isx->dist = t_in;
        isx->penned = (t_in < min_t || t_in > max_t) ? 1.0f : -1.0f;
        isx->contained = 1.0f;
    }
    else if (t_in < min_t)
    {
        isx->dist = t_out;
        if (t_out < min_t)
        {
            isx->penned = 1.0f;
            isx->contained = 1.0f;
        }
        else
        {
            isx->penned = -1.0f;
            isx->contained = -1.0f;
        }
    }
    else
    {
        isx->dist = t_in;
        isx->penned = (t_in <= max_t) ? -1.0f : 1.0f;
        isx->contained = 1.0f;
    }
}

void iSphereIsectSphere(const xSphere* s, const xSphere* p, xIsect* isx)
{
    if (!s || !p || !isx) return;
    xVec3Sub(&isx->norm, &p->center, &s->center);
    isx->dist = xVec3Length(&isx->norm);
    isx->penned = isx->dist - p->r - s->r;
    isx->contained = isx->dist - s->r;
}

void iCylinderIsectVec(const xCylinder* c, const xVec3* v, xIsect* isx)
{
    if (!c || !v || !isx) return;
    F32 dx = v->x - c->center.x;
    F32 dz = v->z - c->center.z;
    if (v->y >= c->center.y - c->h && v->y <= c->center.y + c->h &&
        (dx * dx + dz * dz) <= c->r * c->r)
    {
        isx->penned = -1.0f;
    }
    else
    {
        isx->penned = 1.0f;
    }
}

void iBoxVecDist(const xBox* box, const xVec3* v, xIsect* isx)
{
    if (!box || !v || !isx) return;

    S32 rx = (v->x < box->lower.x) ? 0 : ((v->x <= box->upper.x) ? 1 : 2);
    S32 ry = (v->y < box->lower.y) ? 0 : ((v->y <= box->upper.y) ? 1 : 2);
    S32 rz = (v->z < box->lower.z) ? 0 : ((v->z <= box->upper.z) ? 1 : 2);

    isx->norm.x = (rx == 0) ? (box->lower.x - v->x) : ((rx == 2) ? (box->upper.x - v->x) : 0.0f);
    isx->norm.y = (ry == 0) ? (box->lower.y - v->y) : ((ry == 2) ? (box->upper.y - v->y) : 0.0f);
    isx->norm.z = (rz == 0) ? (box->lower.z - v->z) : ((rz == 2) ? (box->upper.z - v->z) : 0.0f);

    S32 outside_axes = (rx != 1) + (ry != 1) + (rz != 1);
    if (outside_axes > 0)
    {
        U32 code = (U32)(rx * 9 + ry * 3 + rz);
        isx->flags = (isx->flags & ~0x1F000000U) | (code << 24);
        if (outside_axes == 1) isx->flags |= 0x20000000U;
        else if (outside_axes == 2) isx->flags |= 0x40000000U;
        else isx->flags |= 0x80000000U;
    }

    isx->dist = xVec3Length(&isx->norm);
}

void iBoxIsectVec(const xBox* b, const xVec3* v, xIsect* isx)
{
    if (!b || !v || !isx) return;
    if (v->x >= b->lower.x && v->x <= b->upper.x &&
        v->y >= b->lower.y && v->y <= b->upper.y &&
        v->z >= b->lower.z && v->z <= b->upper.z)
    {
        isx->penned = -1.0f;
    }
    else
    {
        isx->penned = 1.0f;
    }
}

namespace
{
bool clip_plane(F32 denom, F32 numer, F32* t_in, F32* t_out)
{
    if (denom > 0.0f)
    {
        if (numer > denom * (*t_out)) return false;
        if (numer > denom * (*t_in)) *t_in = numer / denom;
        return true;
    }
    if (denom < 0.0f)
    {
        if (numer > denom * (*t_in)) return false;
        if (numer > denom * (*t_out)) *t_out = numer / denom;
        return true;
    }
    return (numer <= 0.0f);
}

U32 axis_sphere_code(F32 center, F32 radius, F32 lower, F32 upper)
{
    F32 lo = center - radius;
    F32 hi = center + radius;
    if (lo < lower)
    {
        if (hi < lower) return 2;
        return (hi > upper) ? 0 : 1;
    }
    if (lo > upper) return 5;
    return (hi > upper) ? 4 : 3;
}
} // namespace

void iBoxIsectRay(const xBox* b, const xRay3* r, xIsect* isx)
{
    if (!b || !r || !isx) return;
    F32 min_t = (r->flags & 0x400) ? r->min_t : 0.0f;
    F32 max_t = (r->flags & 0x800) ? r->max_t : 1.0f;

    F32 t_in = -9.9999997e37f;
    F32 t_out = 9.9999997e37f;

    xVec3 ext = {
        0.5f * (b->upper.x - b->lower.x),
        0.5f * (b->upper.y - b->lower.y),
        0.5f * (b->upper.z - b->lower.z)
    };
    xVec3 orig = {
        r->origin.x - 0.5f * (b->lower.x + b->upper.x),
        r->origin.y - 0.5f * (b->lower.y + b->upper.y),
        r->origin.z - 0.5f * (b->lower.z + b->upper.z)
    };

    bool hit = clip_plane(r->dir.x, -orig.x - ext.x, &t_in, &t_out) &&
               clip_plane(-r->dir.x, orig.x - ext.x, &t_in, &t_out) &&
               clip_plane(r->dir.y, -orig.y - ext.y, &t_in, &t_out) &&
               clip_plane(-r->dir.y, orig.y - ext.y, &t_in, &t_out) &&
               clip_plane(r->dir.z, -orig.z - ext.z, &t_in, &t_out) &&
               clip_plane(-r->dir.z, orig.z - ext.z, &t_in, &t_out);

    if (!hit)
    {
        isx->penned = 1.0f;
        isx->contained = 1.0f;
        return;
    }

    if (t_in < min_t)
    {
        isx->dist = t_out;
        if (t_out < min_t)
        {
            isx->penned = 1.0f;
            isx->contained = 1.0f;
        }
        else
        {
            isx->penned = -1.0f;
            isx->contained = -1.0f;
        }
    }
    else
    {
        isx->dist = t_in;
        isx->penned = (t_in <= max_t) ? -1.0f : 1.0f;
        isx->contained = 1.0f;
    }
}

void iBoxIsectSphere(const xBox* box, const xSphere* p, xIsect* isx)
{
    if (!box || !p || !isx) return;

    U32 xcode = axis_sphere_code(p->center.x, p->r, box->lower.x, box->upper.x);
    if (xcode % 3 == 2) { isx->penned = 1.0f; return; }

    U32 ycode = axis_sphere_code(p->center.y, p->r, box->lower.y, box->upper.y);
    if (ycode % 3 == 2) { isx->penned = 1.0f; return; }

    U32 zcode = axis_sphere_code(p->center.z, p->r, box->lower.z, box->upper.z);
    if (zcode % 3 == 2) { isx->penned = 1.0f; return; }

    iBoxIsectVec(box, &p->center, isx);
    if (isx->penned < 0.0f)
    {
        xVec3 mid;
        xVec3Add(&mid, &box->lower, &box->upper);
        xVec3SMulBy(&mid, 0.5f);
        xVec3Sub(&isx->norm, &p->center, &mid);
        isx->dist = xVec3Length(&isx->norm);
        isx->contained = -1.0f;
    }
    else
    {
        isx->flags = xcode | (ycode << 4) | (zcode << 8);
        iBoxVecDist(box, &p->center, isx);
        isx->penned = isx->dist - p->r;
        isx->contained = 1.0f;
    }
}
