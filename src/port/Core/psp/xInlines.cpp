// Out-of-line definitions for functions declared in SB/Core/x headers whose
// retail definitions were TU-private CodeWarrior weak inlines (e.g. xCamera*.inl).
// Under GCC -O2, inline functions are not emitted out-of-line unless instantiated.

#define XVEC3_DEFER_AGGREGATE_HELPERS 1

#include "xMath.h"
#include "xMath2.h"
#include "xMath3.h"
#include "xMathInlines.h"
#include "xVec3.h"
#include "xEnt.h"
#include "xCamera.h"
#include "xFont.h"
#include "xParEmitter.h"
#include "xSnd.h"
#include "iDraw.h"
#include "iCamera.h"

#include <math.h>
#include <string.h>

void xDrawBegin() { iDrawBegin(); }
void xDrawEnd() { iDrawEnd(); }

void xVec3Sub(xVec3* o, const xVec3* a, const xVec3* b)
{
    o->x = a->x - b->x;
    o->y = a->y - b->y;
    o->z = a->z - b->z;
}

void xVec3AddTo(xVec3* o, const xVec3* v)
{
    o->x += v->x;
    o->y += v->y;
    o->z += v->z;
}

void xVec3Inv(xVec3* o, const xVec3* v)
{
    o->x = -v->x;
    o->y = -v->y;
    o->z = -v->z;
}

xVec3 xVec3::create(F32 x, F32 y, F32 z)
{
    xVec3 v = { x, y, z };
    return v;
}

xVec3& xVec3::invert()
{
    this->x = -this->x;
    this->y = -this->y;
    this->z = -this->z;
    return *this;
}

xVec3& xVec3::operator/=(F32 f)
{
    F32 inv = 1.0f / f;
    this->x *= inv;
    this->y *= inv;
    this->z *= inv;
    return *this;
}

xVec3& xVec3::safe_normalize(const xVec3& val)
{
    F32 len = this->length2();
    if (len < 0.000099999997f)
    {
        return (*this = val);
    }
    return (*this *= 1.0f / xsqrt(len));
}

xVec3& xVec3::right_normalize()
{
    return this->safe_normalize(xVec3::m_UnitAxisX);
}

F32 xVec2Dot(const xVec2* a, const xVec2* b)
{
    return a->x * b->x + a->y * b->y;
}

void xVec2Init(xVec2* v, F32 _x, F32 _y)
{
    v->x = _x;
    v->y = _y;
}

F32 xVec2::length() const
{
    return xsqrt(this->x * this->x + this->y * this->y);
}

xVec2& xVec2::operator=(F32 f)
{
    this->x = f;
    this->y = f;
    return *this;
}

void xMat4x3Copy(xMat4x3* o, const xMat4x3* m)
{
    memcpy(o, m, sizeof(xMat4x3));
}

void xMat4x3Identity(xMat4x3* m)
{
    xMat4x3Copy(m, &g_I3);
}

void xMat3x3LookAt(xMat3x3* m, const xVec3* pos, const xVec3* at)
{
    xVec3 v;
    xVec3Sub(&v, at, pos);
    xMat3x3LookVec(m, &v);
}

void xQuatConj(xQuat* o, const xQuat* q)
{
    o->s = q->s;
    xVec3Inv(&o->v, &q->v);
}

void xBoxFromSphere(xBox& box, const xSphere& o)
{
    box.lower.x = o.center.x - o.r;
    box.lower.y = o.center.y - o.r;
    box.lower.z = o.center.z - o.r;
    box.upper.x = o.center.x + o.r;
    box.upper.y = o.center.y + o.r;
    box.upper.z = o.center.z + o.r;
}

U32 xEntIsVisible(const xEnt* ent)
{
    return (ent->flags & 0x81) == 0x1;
}

void xCameraSetFOV(xCamera* cam, F32 fov)
{
    cam->fov = fov;
    iCameraSetFOV(cam->lo_cam, fov);
}

F32 xCameraGetFOV(const xCamera* cam)
{
    return cam->fov;
}

F32 xrmod(F32 ang)
{
    F32 frac = 0.15915494f * ang;
    if (frac < 0.0f)
    {
        return (frac - ::ceilf(frac) + 1.0f) * 6.2831855f;
    }
    if (frac >= 1.0f)
    {
        return (frac - ::floorf(frac)) * 6.2831855f;
    }
    return ang;
}

F32 xfmod(F32 a, F32 b)
{
    return ::fmodf(a, b);
}

F32 xacos(F32 x)
{
    return ::acosf(x);
}

F32 xexp(F32 x)
{
    return ::expf(x);
}

template <>
F32 range_limit<F32>(F32 v, F32 minv, F32 maxv)
{
    if (v <= minv) return minv;
    if (v >= maxv) return maxv;
    return v;
}

template <>
basic_rect<F32>& basic_rect<F32>::assign(F32 x, F32 y, F32 w, F32 h)
{
    this->x = x;
    this->y = y;
    this->w = w;
    this->h = h;
    return *this;
}

template <>
basic_rect<F32>& basic_rect<F32>::scale(F32 s_x, F32 s_y)
{
    this->x *= s_x;
    this->y *= s_y;
    this->w *= s_x;
    this->h *= s_y;
    return *this;
}

void xfont::render(const char* text, F32 x, F32 y) const
{
    start_render();
    irender(text, x, y);
    stop_render();
}

xPar* xParEmitterEmit(xParEmitter* pe, F32 dt)
{
    return xParEmitterEmit(pe, dt, dt);
}

template <>
sound_queue<4>::sound_queue()
{
    this->head = 0;
    this->tail = 0;
}

xVec3* LERP(F32 t, xVec3* dst, const xVec3* a, const xVec3* b)
{
    dst->x = a->x + t * (b->x - a->x);
    dst->y = a->y + t * (b->y - a->y);
    dst->z = a->z + t * (b->z - a->z);
    return dst;
}

xVec3* SMOOTH(F32 t, xVec3* dst, const xVec3* a, const xVec3* b)
{
    F32 e = EASE(t);
    return LERP(e, dst, a, b);
}
