#include "rw_psp_internal.h"
#include "psp_ptank_layout.h"
#include <rpcollis.h>
#include <rpptank.h>
#include <rtintsec.h>
#include <rwsdk/driver/gcn/dlrendst.h>

extern "C" {
#include "platform.h"
}

#include <ctype.h>
#include <math.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

namespace
{
RwGlobals s_rw_globals;

void* psp_default_malloc(size_t s) { return platform_allocate(s ? s : 1); }
void psp_default_free(void* p) { platform_free(p); }
void* psp_default_realloc(void* p, size_t s)
{
    void* n = platform_allocate(s ? s : 1);
    platform_free(p);
    return n;
}
void* psp_default_calloc(size_t n, size_t s)
{
    size_t tot = n * s;
    void* p = platform_allocate(tot ? tot : 1);
    if (p && tot) memset(p, 0, tot);
    return p;
}

RwChar* psp_strupr(RwChar* s)
{
    if (!s) return NULL;
    for (RwChar* p = s; *p; ++p) *p = (RwChar)toupper((unsigned char)*p);
    return s;
}

RwChar* psp_strlwr(RwChar* s)
{
    if (!s) return NULL;
    for (RwChar* p = s; *p; ++p) *p = (RwChar)tolower((unsigned char)*p);
    return s;
}

RwInt32 psp_vsprintf(RwChar* dst, const RwChar* fmt, va_list args)
{
    return vsprintf(dst, fmt, args);
}

void set_identity_matrix(RwMatrix* m)
{
    if (!m) return;
    memset(m, 0, sizeof(*m));
    m->right.x = 1.0f;
    m->up.y = 1.0f;
    m->at.z = 1.0f;
}
struct PspPTankAtomicWrap
{
    RpAtomic atomic;
    RpPTankAtomicExtPrv* ptank_ptr;
    RpPTankAtomicExtPrv ptank;
    PspGeometryWrap geom;
    RpMaterial* mat_ptr;
    RpMaterial mat;
};

} // namespace

extern "C" {

RwGlobals* RwEngineInstance = &s_rw_globals;
RwInt32 _rpPTankAtomicDataOffset = (RwInt32)offsetof(PspPTankAtomicWrap, ptank_ptr);
RwInt32 _rpCollisionGeometryDataOffset = (RwInt32)offsetof(PspGeometryWrap, coll_data);

void psp_rw_init_engine(RwMemoryFunctions* memFns)
{
    memset(&s_rw_globals, 0, sizeof(s_rw_globals));
    if (memFns)
    {
        s_rw_globals.memoryFuncs = *memFns;
    }
    else
    {
        s_rw_globals.memoryFuncs.rwmalloc = psp_default_malloc;
        s_rw_globals.memoryFuncs.rwfree = psp_default_free;
        s_rw_globals.memoryFuncs.rwrealloc = psp_default_realloc;
        s_rw_globals.memoryFuncs.rwcalloc = psp_default_calloc;
    }
    s_rw_globals.stringFuncs.vecSprintf  = (vecSprintfFunc)sprintf;
    s_rw_globals.stringFuncs.vecVsprintf = (vecVsprintfFunc)psp_vsprintf;
    s_rw_globals.stringFuncs.vecStrcpy   = (vecStrcpyFunc)strcpy;
    s_rw_globals.stringFuncs.vecStrncpy  = (vecStrncpyFunc)strncpy;
    s_rw_globals.stringFuncs.vecStrcat   = (vecStrcatFunc)strcat;
    s_rw_globals.stringFuncs.vecStrncat  = (vecStrncatFunc)strncat;
    s_rw_globals.stringFuncs.vecStrrchr  = (vecStrrchrFunc)strrchr;
    s_rw_globals.stringFuncs.vecStrchr   = (vecStrchrFunc)strchr;
    s_rw_globals.stringFuncs.vecStrstr   = (vecStrstrFunc)strstr;
    s_rw_globals.stringFuncs.vecStrcmp   = (vecStrcmpFunc)strcmp;
    s_rw_globals.stringFuncs.vecStrncmp  = (vecStrncmpFunc)strncmp;
    s_rw_globals.stringFuncs.vecStricmp  = (vecStricmpFunc)strcasecmp;
    s_rw_globals.stringFuncs.vecStrlen   = (vecStrlenFunc)strlen;
    s_rw_globals.stringFuncs.vecStrupr   = (vecStruprFunc)psp_strupr;
    s_rw_globals.stringFuncs.vecStrlwr   = (vecStrlwrFunc)psp_strlwr;
    s_rw_globals.stringFuncs.vecStrtok   = (vecStrtokFunc)strtok;
    s_rw_globals.stringFuncs.vecSscanf   = (vecSscanfFunc)sscanf;

    s_rw_globals.dOpenDevice.fpRenderStateSet = psp_gu_render_state_set;
    s_rw_globals.dOpenDevice.fpRenderStateGet = psp_gu_render_state_get;
    s_rw_globals.dOpenDevice.fpIm2DRenderPrimitive = psp_gu_im2d_render_primitive;
    s_rw_globals.dOpenDevice.fpIm2DRenderIndexedPrimitive = psp_gu_im2d_render_indexed_primitive;
    RwEngineInstance = &s_rw_globals;
}

void psp_rw_shutdown_engine(void)
{
    psp_gu_shutdown();
    s_rw_globals.curCamera = NULL;
}

// ============================================================================
// Core / Engine / RenderState / Error
// ============================================================================
RwBool RwRenderStateSet(RwRenderState state, void* value)
{
    return psp_gu_render_state_set(state, value);
}

RwBool RwRenderStateGet(RwRenderState state, void* value)
{
    return psp_gu_render_state_get(state, value);
}

RwError* RwErrorGet(RwError* code)
{
    if (code)
    {
        code->pluginID = 0;
        code->errorCode = 0;
    }
    return code;
}

RwInt32 RwEngineGetCurrentVideoMode(void) { return 0; }

RwVideoMode* RwEngineGetVideoModeInfo(RwVideoMode* modeinfo, RwInt32)
{
    if (modeinfo)
    {
        memset(modeinfo, 0, sizeof(*modeinfo));
        modeinfo->width = 640;
        modeinfo->height = 480;
        modeinfo->depth = 32;
        modeinfo->refRate = 60;
    }
    return modeinfo;
}

void* RwMemNative32(void* mem, RwUInt32) { return mem; }

void RwGameCubeSetAlphaCompare(RwInt32, RwUInt8, RwInt32, RwInt32, RwUInt8) {}
void RwGameCubeSetMinRetraceCount(RwUInt32) {}
void RwGameCubeCameraTextureFlush(RwRaster*, RwBool) {}
void _rwDlRenderStateSetZCompLoc(RwBool) {}
RxRenderStateVector* RxRenderStateVectorLoadDriverState(RxRenderStateVector* rsvp)
{
    if (!rsvp) return NULL;
    memset(rsvp, 0, sizeof(*rsvp));

    void* val = NULL;
    psp_gu_render_state_get(rwRENDERSTATESRCBLEND, &val);
    rsvp->SrcBlend = val ? (RwBlendFunction)(uintptr_t)val : rwBLENDSRCALPHA;
    psp_gu_render_state_get(rwRENDERSTATEDESTBLEND, &val);
    rsvp->DestBlend = val ? (RwBlendFunction)(uintptr_t)val : rwBLENDINVSRCALPHA;
    psp_gu_render_state_get(rwRENDERSTATESHADEMODE, &val);
    rsvp->ShadeMode = val ? (RwShadeMode)(uintptr_t)val : rwSHADEMODEGOURAUD;
    psp_gu_render_state_get(rwRENDERSTATETEXTURERASTER, &val);
    rsvp->TextureRaster = (RwRaster*)val;

    RwUInt32 flags = 0;
    psp_gu_render_state_get(rwRENDERSTATEZTESTENABLE, &val);
    if (val) flags |= (1u << 1);
    psp_gu_render_state_get(rwRENDERSTATEZWRITEENABLE, &val);
    if (val) flags |= (1u << 2);
    psp_gu_render_state_get(rwRENDERSTATEVERTEXALPHAENABLE, &val);
    if (val) flags |= (1u << 3);
    rsvp->Flags = flags;
    return rsvp;
}

// ============================================================================
// Math / Vector / Matrix / Frame helpers
// (RwFrameCreate/Destroy/Hierarchy/HAnim are in rw_stream.cpp)
// ============================================================================
RwReal _rwInvSqrt(RwReal num)
{
    return (num > 0.0f) ? (1.0f / sqrtf(num)) : 0.0f;
}

RwReal RwV3dLength(const RwV3d* in)
{
    if (!in) return 0.0f;
    return sqrtf(in->x * in->x + in->y * in->y + in->z * in->z);
}

RwReal RwV3dNormalize(RwV3d* out, const RwV3d* in)
{
    if (!out || !in) return 0.0f;
    RwReal len = RwV3dLength(in);
    if (len > 1e-6f)
    {
        RwReal inv = 1.0f / len;
        out->x = in->x * inv;
        out->y = in->y * inv;
        out->z = in->z * inv;
    }
    else
    {
        out->x = 0.0f;
        out->y = 0.0f;
        out->z = 0.0f;
    }
    return len;
}

RwV3d* RwV3dTransformPoints(RwV3d* pointsOut, const RwV3d* pointsIn, RwInt32 numPoints, const RwMatrix* matrix)
{
    if (!pointsOut || !pointsIn || !matrix) return pointsOut;
    for (RwInt32 i = 0; i < numPoints; ++i)
    {
        RwV3d p = pointsIn[i];
        pointsOut[i].x = p.x * matrix->right.x + p.y * matrix->up.x + p.z * matrix->at.x + matrix->pos.x;
        pointsOut[i].y = p.x * matrix->right.y + p.y * matrix->up.y + p.z * matrix->at.y + matrix->pos.y;
        pointsOut[i].z = p.x * matrix->right.z + p.y * matrix->up.z + p.z * matrix->at.z + matrix->pos.z;
    }
    return pointsOut;
}

RwMatrix* RwMatrixUpdate(RwMatrix* matrix) { return matrix; }

static void mul_rwmat(RwMatrix* dst, const RwMatrix* a, const RwMatrix* b)
{
    RwMatrix r;
    memset(&r, 0, sizeof(r));
    r.right.x = a->right.x * b->right.x + a->right.y * b->up.x + a->right.z * b->at.x;
    r.right.y = a->right.x * b->right.y + a->right.y * b->up.y + a->right.z * b->at.y;
    r.right.z = a->right.x * b->right.z + a->right.y * b->up.z + a->right.z * b->at.z;

    r.up.x = a->up.x * b->right.x + a->up.y * b->up.x + a->up.z * b->at.x;
    r.up.y = a->up.x * b->right.y + a->up.y * b->up.y + a->up.z * b->at.y;
    r.up.z = a->up.x * b->right.z + a->up.y * b->up.z + a->up.z * b->at.z;

    r.at.x = a->at.x * b->right.x + a->at.y * b->up.x + a->at.z * b->at.x;
    r.at.y = a->at.x * b->right.y + a->at.y * b->up.y + a->at.z * b->at.y;
    r.at.z = a->at.x * b->right.z + a->at.y * b->up.z + a->at.z * b->at.z;

    r.pos.x = a->pos.x * b->right.x + a->pos.y * b->up.x + a->pos.z * b->at.x + b->pos.x;
    r.pos.y = a->pos.x * b->right.y + a->pos.y * b->up.y + a->pos.z * b->at.y + b->pos.y;
    r.pos.z = a->pos.x * b->right.z + a->pos.y * b->up.z + a->pos.z * b->at.z + b->pos.z;
    *dst = r;
}

static void apply_rwmat_combine(RwMatrix* matrix, const RwMatrix* op, RwOpCombineType combine)
{
    if (combine == rwCOMBINEREPLACE)
    {
        *matrix = *op;
    }
    else if (combine == rwCOMBINEPRECONCAT)
    {
        mul_rwmat(matrix, op, matrix);
    }
    else
    {
        mul_rwmat(matrix, matrix, op);
    }
}

RwMatrix* RwMatrixTranslate(RwMatrix* matrix, const RwV3d* translation, RwOpCombineType combine)
{
    if (matrix && translation)
    {
        RwMatrix t;
        set_identity_matrix(&t);
        t.pos = *translation;
        apply_rwmat_combine(matrix, &t, combine);
    }
    return matrix;
}

RwMatrix* RwMatrixScale(RwMatrix* matrix, const RwV3d* scale, RwOpCombineType combine)
{
    if (matrix && scale)
    {
        RwMatrix s;
        memset(&s, 0, sizeof(s));
        s.right.x = scale->x;
        s.up.y = scale->y;
        s.at.z = scale->z;
        apply_rwmat_combine(matrix, &s, combine);
    }
    return matrix;
}

RwMatrix* RwMatrixInvert(RwMatrix* matrixDst, const RwMatrix* matrixSrc)
{
    if (!matrixDst) return NULL;
    if (!matrixSrc) { set_identity_matrix(matrixDst); return matrixDst; }
    // Ledge grabs use inverse(previous platform) * current platform. Transposing
    // is only an inverse for an orthonormal basis: HB02's bed has scale 1.5,
    // which otherwise expands the ledge positions by 2.25 on every update.
    // Use the full affine inverse, including nonuniform scale and shear.
    const RwMatrix tmp = *matrixSrc; // Support matrixDst == matrixSrc.
    RwMatrix result;
    memset(&result, 0, sizeof(result));
    result.right.x = tmp.up.y * tmp.at.z - tmp.up.z * tmp.at.y;
    result.right.y = tmp.at.y * tmp.right.z - tmp.at.z * tmp.right.y;
    result.right.z = tmp.right.y * tmp.up.z - tmp.right.z * tmp.up.y;
    const RwReal det = tmp.right.x * result.right.x +
                       tmp.up.x * result.right.y + tmp.at.x * result.right.z;
    // Match the open RW general inverse's finite cofactor fallback for det=0.
    const RwReal invdet = (det != 0.0f) ? 1.0f / det : 1.0f;
    result.right.x *= invdet;
    result.right.y *= invdet;
    result.right.z *= invdet;
    result.up.x = invdet * (tmp.up.z * tmp.at.x - tmp.up.x * tmp.at.z);
    result.up.y = invdet * (tmp.at.z * tmp.right.x - tmp.at.x * tmp.right.z);
    result.up.z = invdet * (tmp.right.z * tmp.up.x - tmp.right.x * tmp.up.z);
    result.at.x = invdet * (tmp.up.x * tmp.at.y - tmp.up.y * tmp.at.x);
    result.at.y = invdet * (tmp.at.x * tmp.right.y - tmp.at.y * tmp.right.x);
    result.at.z = invdet * (tmp.right.x * tmp.up.y - tmp.right.y * tmp.up.x);
    result.pos.x = -(tmp.pos.x * result.right.x + tmp.pos.y * result.up.x + tmp.pos.z * result.at.x);
    result.pos.y = -(tmp.pos.x * result.right.y + tmp.pos.y * result.up.y + tmp.pos.z * result.at.y);
    result.pos.z = -(tmp.pos.x * result.right.z + tmp.pos.y * result.up.z + tmp.pos.z * result.at.z);
    *matrixDst = result;
    return matrixDst;
}

RwMatrix* RwFrameGetLTM(RwFrame* frame)
{
    if (!frame) return NULL;
    return &frame->ltm;
}

RwFrame* RwFrameTransform(RwFrame* frame, const RwMatrix* matrix, RwOpCombineType combine)
{
    if (frame && matrix)
    {
        apply_rwmat_combine(&frame->modelling, matrix, combine);
        frame->ltm = frame->modelling;
    }
    return frame;
}

RwFrame* RwFrameTranslate(RwFrame* frame, const RwV3d* v, RwOpCombineType combine)
{
    if (frame)
    {
        RwMatrixTranslate(&frame->modelling, v, combine);
        frame->ltm = frame->modelling;
    }
    return frame;
}

RwFrame* RwFrameRotate(RwFrame* frame, const RwV3d* axis, RwReal angle, RwOpCombineType combine)
{
    if (!frame || !axis) return frame;
    float len = sqrtf(axis->x * axis->x + axis->y * axis->y + axis->z * axis->z);
    if (len <= 1e-6f) return frame;
    float x = axis->x / len;
    float y = axis->y / len;
    float z = axis->z / len;
    float rad = angle * (3.14159265358979323846f / 180.0f);
    float c = cosf(rad);
    float s = sinf(rad);
    float t = 1.0f - c;

    RwMatrix r;
    memset(&r, 0, sizeof(r));
    r.right.x = t * x * x + c;     r.right.y = t * x * y + s * z; r.right.z = t * x * z - s * y;
    r.up.x    = t * x * y - s * z; r.up.y    = t * y * y + c;     r.up.z    = t * y * z + s * x;
    r.at.x    = t * x * z + s * y; r.at.y    = t * y * z - s * x; r.at.z    = t * z * z + c;
    apply_rwmat_combine(&frame->modelling, &r, combine);
    frame->ltm = frame->modelling;
    return frame;
}
RwFrame* RwFrameOrthoNormalize(RwFrame* frame) { return frame; }
RwFrame* RwFrameUpdateObjects(RwFrame* frame)
{
    if (frame) frame->ltm = frame->modelling;
    return frame;
}
RwBool _rwFrameSyncDirty(void) { return TRUE; }

void _rwObjectHasFrameSetFrame(void* object, RwFrame* frame)
{
    if (object)
    {
        ((RwObjectHasFrame*)object)->object.parent = frame;
    }
}

// ============================================================================
// Camera (BeginUpdate/EndUpdate/Clear/ShowRaster/FrustumTest are in rw_gu.cpp)
// ============================================================================
RwCamera* RwCameraCreate(void)
{
    RwCamera* cam = (RwCamera*)RwCalloc(1, sizeof(RwCamera));
    if (cam)
    {
        cam->beginUpdate = psp_gu_camera_begin_update;
        cam->endUpdate = psp_gu_camera_end_update;
        cam->nearPlane = 0.05f;
        cam->farPlane = 400.0f;
        cam->viewWindow.x = 1.0f;
        cam->viewWindow.y = 1.0f;
        set_identity_matrix(&cam->viewMatrix);
    }
    return cam;
}

RwBool RwCameraDestroy(RwCamera* camera)
{
    if (camera)
    {
        if (s_rw_globals.curCamera == camera) s_rw_globals.curCamera = NULL;
        RwFree(camera);
    }
    return TRUE;
}

RwCamera* RwCameraSetViewWindow(RwCamera* camera, const RwV2d* viewWindow)
{
    if (camera && viewWindow) camera->viewWindow = *viewWindow;
    return camera;
}
RwCamera* RwCameraSetNearClipPlane(RwCamera* camera, RwReal nearClip)
{
    if (camera) camera->nearPlane = nearClip;
    return camera;
}
RwCamera* RwCameraSetFarClipPlane(RwCamera* camera, RwReal farClip)
{
    if (camera) camera->farPlane = farClip;
    return camera;
}
RwCamera* RwCameraSetProjection(RwCamera* camera, RwCameraProjection projection)
{
    if (camera) camera->projectionType = projection;
    return camera;
}
RpWorld* RwCameraGetWorld(const RwCamera*)
{
    // Cameras are parented to RwFrame, not RpWorld; avoid type confusion.
    return NULL;
}

// ============================================================================
// Immediate Mode 2D / 3D (rendering is in rw_gu.cpp)
// ============================================================================
RwReal RwIm2DGetNearScreenZ(void) { return 0.0f; }
RwReal RwIm2DGetFarScreenZ(void) { return 1.0f; }

// ============================================================================
// Image (Raster/Texture/TexDictionary are in rw_stream.cpp)
// ============================================================================
RwImage* RwImageCreate(RwInt32 width, RwInt32 height, RwInt32 depth)
{
    RwImage* img = (RwImage*)RwCalloc(1, sizeof(RwImage));
    if (img)
    {
        img->width = width;
        img->height = height;
        img->depth = depth;
        img->stride = width * ((depth > 0 ? depth : 32) / 8);
    }
    return img;
}

RwImage* RwImageAllocatePixels(RwImage* image)
{
    if (!image) return NULL;
    size_t sz = (size_t)(image->stride > 0 ? image->stride : image->width * 4) * (size_t)(image->height > 0 ? image->height : 1);
    image->cpPixels = (RwUInt8*)RwCalloc(1, sz ? sz : 1);
    return image;
}

// RwImageSetFromRaster is implemented in rw_stream.cpp (unswizzles PspRasterWrap).

RwBool RwImageDestroy(RwImage* image)
{
    if (image)
    {
        if (image->cpPixels) RwFree(image->cpPixels);
        RwFree(image);
    }
    return TRUE;
}

// ============================================================================
// World / Light / Atomic / Geometry helpers
// (Clump/Atomic/Geometry/Mesh/Skin/MatFX streaming & lists are in rw_stream.cpp)
// ============================================================================
RpWorld* RpWorldCreate(RwBBox* boundingBox)
{
    RpWorld* w = (RpWorld*)RwCalloc(1, sizeof(RpWorld));
    if (w && boundingBox) w->boundingBox = *boundingBox;
    return w;
}
RwBool RpWorldDestroy(RpWorld* world)
{
    if (world) RwFree(world);
    return TRUE;
}
RpWorld* RpWorldStreamRead(RwStream*) { return NULL; }
RpWorld* RpWorldAddCamera(RpWorld* world, RwCamera*) { return world; }
RpWorld* RpWorldRemoveCamera(RpWorld* world, RwCamera*) { return world; }
RpWorld* RpWorldAddLight(RpWorld* world, RpLight*) { return world; }
RpWorld* RpWorldRemoveLight(RpWorld* world, RpLight*) { return world; }

RpLight* RpLightCreate(RwInt32 type)
{
    RpLight* l = (RpLight*)RwCalloc(1, sizeof(RpLight));
    if (l) l->object.object.subType = (RwUInt8)type;
    return l;
}
RwBool RpLightDestroy(RpLight* light)
{
    if (light) RwFree(light);
    return TRUE;
}
RpLight* RpLightSetColor(RpLight* light, const RwRGBAReal* color)
{
    if (light && color) light->color = *color;
    return light;
}
RpLight* RpLightSetRadius(RpLight* light, RwReal radius)
{
    if (light) light->radius = radius;
    return light;
}
RpLight* RpLightSetConeAngle(RpLight* light, RwReal) { return light; }

// AtomicDefaultRenderCallBack is implemented in rw_gu.cpp.
RpAtomic* RpAtomicSetFrame(RpAtomic* atomic, RwFrame* frame)
{
    if (atomic) atomic->object.object.parent = frame;
    return atomic;
}
RwBool RpAtomicInstance(RpAtomic*) { return TRUE; }
RpAtomic* RpAtomicStreamRead(RwStream*) { return NULL; }
RpAtomic* RpAtomicStreamWrite(RpAtomic* atomic, RwStream*) { return atomic; }
void _rpAtomicResyncInterpolatedSphere(RpAtomic*) {}

RpGeometry* RpGeometryCreate(RwInt32 numVerts, RwInt32 numTriangles, RwUInt32 format)
{
    // This minimal backend does not allocate RW vertex/morph/triangle buffers dynamically;
    // fail explicitly instead of returning a half-initialized geometry that crashes callers.
    if (numVerts > 0 || numTriangles > 0) return NULL;
    PspGeometryWrap* gw = (PspGeometryWrap*)RwCalloc(1, sizeof(PspGeometryWrap));
    RpGeometry* g = gw ? &gw->geom : NULL;
    if (g)
    {
        g->numVertices = numVerts;
        g->numTriangles = numTriangles;
        g->flags = format;
        g->refCount = 1;
    }
    return g;
}
RpGeometry* RpGeometryLock(RpGeometry* geometry, RwInt32 lockMode)
{
    if (geometry) psp_gu_geometry_on_lock(geometry, lockMode);
    return geometry;
}
RpGeometry* RpGeometryUnlock(RpGeometry* geometry)
{
    if (geometry) psp_gu_geometry_on_verts_modified(geometry);
    return geometry;
}
const RpGeometry* RpGeometryTriangleSetVertexIndices(const RpGeometry* geometry, RpTriangle* triangle,
                                                     RwUInt16 vert1, RwUInt16 vert2, RwUInt16 vert3)
{
    if (triangle)
    {
        triangle->vertIndex[0] = vert1;
        triangle->vertIndex[1] = vert2;
        triangle->vertIndex[2] = vert3;
    }
    return geometry;
}
const RpGeometry* RpGeometryTriangleGetVertexIndices(const RpGeometry* geometry, const RpTriangle* triangle,
                                                     RwUInt16* vert1, RwUInt16* vert2, RwUInt16* vert3)
{
    if (triangle)
    {
        if (vert1) *vert1 = triangle->vertIndex[0];
        if (vert2) *vert2 = triangle->vertIndex[1];
        if (vert3) *vert3 = triangle->vertIndex[2];
    }
    return geometry;
}
RpGeometry* RpGeometryTriangleSetMaterial(RpGeometry* geometry, RpTriangle*, RpMaterial*) { return geometry; }
RpMaterial* RpGeometryTriangleGetMaterial(const RpGeometry*, const RpTriangle*) { return NULL; }
RpMaterial* RpMaterialSetTexture(RpMaterial* material, RwTexture* texture)
{
    if (material) material->texture = texture;
    return material;
}
const RpMorphTarget* RpMorphTargetCalcBoundingSphere(const RpMorphTarget* mt, RwSphere* boundingSphere)
{
    if (!boundingSphere) return mt;
    memset(boundingSphere, 0, sizeof(*boundingSphere));
    if (!mt || !mt->verts || !mt->parentGeom || mt->parentGeom->numVertices <= 0) return mt;

    const RwV3d* verts = mt->verts;
    RwInt32 n = mt->parentGeom->numVertices;
    RwV3d mn = verts[0];
    RwV3d mx = verts[0];
    for (RwInt32 i = 1; i < n; ++i)
    {
        if (verts[i].x < mn.x) mn.x = verts[i].x;
        if (verts[i].y < mn.y) mn.y = verts[i].y;
        if (verts[i].z < mn.z) mn.z = verts[i].z;
        if (verts[i].x > mx.x) mx.x = verts[i].x;
        if (verts[i].y > mx.y) mx.y = verts[i].y;
        if (verts[i].z > mx.z) mx.z = verts[i].z;
    }
    RwV3d c = { 0.5f * (mn.x + mx.x), 0.5f * (mn.y + mx.y), 0.5f * (mn.z + mx.z) };
    float r2 = 0.0f;
    for (RwInt32 i = 0; i < n; ++i)
    {
        float dx = verts[i].x - c.x;
        float dy = verts[i].y - c.y;
        float dz = verts[i].z - c.z;
        float d2 = dx * dx + dy * dy + dz * dz;
        if (d2 > r2) r2 = d2;
    }
    boundingSphere->center = c;
    boundingSphere->radius = sqrtf(r2);
    return mt;
}

// ============================================================================
// Plugins: PTank, Collision, Intersection
// ============================================================================
RpAtomic* RpPTankAtomicCreate(RwInt32 maxParticleNum, RwUInt32 dataFlags, RwUInt32 platFlags)
{
    PspPTankAtomicWrap* w = (PspPTankAtomicWrap*)RwCalloc(1, sizeof(PspPTankAtomicWrap));
    if (!w) return NULL;
    w->ptank_ptr = &w->ptank;
    w->atomic.renderCallBack = psp_gu_ptank_render_callback;
    w->atomic.object.object.flags = rpATOMICRENDER;
    w->atomic.geometry = &w->geom.geom;
    w->mat.refCount = 1;
    w->mat.color.red = 255;
    w->mat.color.green = 255;
    w->mat.color.blue = 255;
    w->mat.color.alpha = 255;
    w->mat_ptr = &w->mat;
    w->geom.geom.refCount = 1;
    w->geom.geom.matList.materials = &w->mat_ptr;
    w->geom.geom.matList.numMaterials = 1;
    w->geom.geom.matList.space = 1;

    w->ptank.maxPCount = maxParticleNum;
    w->ptank.actPCount = 0;
    w->ptank.platFlags = platFlags;
    w->ptank.defaultRenderCB = psp_gu_ptank_render_callback;
    w->ptank.publicData.format.dataFlags = (RwInt32)dataFlags;
    w->ptank.publicData.srcBlend = rwBLENDSRCALPHA;
    w->ptank.publicData.dstBlend = rwBLENDINVSRCALPHA;
    w->ptank.publicData.vertexAlphaBlend = TRUE;
    w->ptank.publicData.cSize.x = 1.0f;
    w->ptank.publicData.cSize.y = 1.0f;
    w->ptank.publicData.cColor.red = 255;
    w->ptank.publicData.cColor.green = 255;
    w->ptank.publicData.cColor.blue = 255;
    w->ptank.publicData.cColor.alpha = 255;
    w->ptank.publicData.cUV[0].u = 0.0f; w->ptank.publicData.cUV[0].v = 0.0f;
    w->ptank.publicData.cUV[1].u = 1.0f; w->ptank.publicData.cUV[1].v = 0.0f;
    w->ptank.publicData.cUV[2].u = 0.0f; w->ptank.publicData.cUV[2].v = 1.0f;
    w->ptank.publicData.cUV[3].u = 1.0f; w->ptank.publicData.cUV[3].v = 1.0f;
    set_identity_matrix(&w->ptank.publicData.cMatrix);

    if (maxParticleNum > 0)
    {
        const PspPTankLayoutPlan plan = psp_ptank_compute_layout((uint32_t)maxParticleNum, (uint32_t)dataFlags);
        if (plan.total_bytes > 0u)
        {
            RwUInt8* buf = (RwUInt8*)RwCalloc(1, plan.total_bytes);
            w->ptank.rawdata = buf;
            w->ptank.publicData.data = buf;
            if (buf)
            {
                for (int bit = 0; bit < 9; ++bit)
                {
                    if (plan.clusters[bit].active)
                    {
                        w->ptank.publicData.clusters[bit].data = buf + plan.clusters[bit].offset;
                        w->ptank.publicData.clusters[bit].stride = (RwInt32)plan.clusters[bit].stride;
                    }
                }
            }
        }
    }
    return &w->atomic;
}

void RpPTankAtomicDestroy(RpAtomic* ptank)
{
    if (!ptank) return;
    PspPTankAtomicWrap* w = (PspPTankAtomicWrap*)ptank;
    if (w->ptank.rawdata)
    {
        RwFree(w->ptank.rawdata);
        w->ptank.rawdata = NULL;
    }
    RwFree(w);
}

RwBool RpPTankAtomicLock(RpAtomic* atomic, RpPTankLockStruct* dst, RwUInt32 dataFlags, RpPTankLockFlags)
{
    if (!dst) return FALSE;
    memset(dst, 0, sizeof(*dst));
    if (!atomic) return FALSE;
    RpPTankAtomicExtPrv* prv = RPATOMICPTANKPLUGINDATA(atomic);
    if (!prv) return FALSE;
    for (int bit = 0; bit < 9; ++bit)
    {
        if (dataFlags & (1U << bit))
        {
            *dst = prv->publicData.clusters[bit];
            return dst->data != NULL ? TRUE : FALSE;
        }
    }
    return FALSE;
}

RpAtomic* RpPTankAtomicUnlock(RpAtomic* atomic) { return atomic; }

// RpCollisionWorldForAllIntersections, RpAtomicForAllIntersections,
// RtIntersectionSphereTriangle, and RtIntersectionBBoxTriangle are in rw_collision.cpp.

} // extern "C"
