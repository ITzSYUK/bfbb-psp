// PSP scalar translation of bfbb-zcanann Core/p2/iParMgr.cpp (CC0-1.0).
// PS2 is the reference: cached textures, pivots, UVs and signed streak length.
// VU clipping/submission is replaced by the existing PSP GU Im3D clipper.
#include "iParMgr.h"
#include "zGlobals.h"
#include "zParSys.h"

#include <types.h>
#include <string.h>
#include <rwplcore.h>

#if defined(__PSP__) || defined(__mips__)
extern "C" int psp_gu_sphere_visible(float x, float y, float z, float r);
extern "C" unsigned int psp_gu_get_cull_epoch(void);
extern "C" int psp_gu_draw_indexed_sprites(const RwIm3DVertex* vertices, unsigned count);
extern "C" int psp_gu_draw_indexed_im3d(const RwIm3DVertex* vertices, unsigned vcount,
                                        const U16* indices, unsigned icount);
static unsigned int s_par_cam_epoch = 0u;
static const RwCamera* s_par_cam_ptr = NULL;
static inline bool par_sphere_visible(float x, float y, float z, float r)
{
    return psp_gu_sphere_visible(x, y, z, r) != 0;
}
#else
static inline bool par_sphere_visible(float, float, float, float) { return true; }
#endif
static inline float par_absf(float x) { return x < 0.0f ? -x : x; }


tagiRenderArrays gRenderArr;
tagiRenderInput gRenderBuffer;

void iRenderInit()
{
    gRenderBuffer.m_mode = 0;
    gRenderBuffer.m_indexCount = gRenderBuffer.m_vertexCount = 0;
    gRenderBuffer.m_vertexTypeSize = sizeof(RwIm3DVertex);
    gRenderBuffer.m_index = gRenderArr.m_index;
    gRenderBuffer.m_vertex = gRenderArr.m_vertex;
    gRenderBuffer.m_vertexTZ = gRenderArr.m_vertexTZ;
#if defined(__PSP__) || defined(__mips__)
    s_par_cam_epoch = 0u;
    s_par_cam_ptr = NULL;
#endif
}

static void draw_triangles_expanded(const RwIm3DVertex* vertices, S32 dataSize,
                                    const U16* index, S32 indexSize)
{
    const S32 count = indexSize ? indexSize : dataSize;
    // Expand indexed triangles in bounded batches for the existing GU clipper.
    static RwIm3DVertex batch[384];
    S32 used = 0;
    for (S32 i = 0; i + 2 < count; i += 3)
    {
        S32 a = indexSize ? index[i] : i;
        S32 b = indexSize ? index[i + 1] : i + 1;
        S32 c = indexSize ? index[i + 2] : i + 2;
        if (a >= dataSize || b >= dataSize || c >= dataSize) continue;
        batch[used++] = vertices[a];
        batch[used++] = vertices[b];
        batch[used++] = vertices[c];
        if (used == 384 || i + 5 >= count)
        {
            if (RwIm3DTransform(batch, used, NULL, rwIM3D_VERTEXUV))
            {
                RwIm3DRenderPrimitive(rwPRIMTYPETRILIST);
                RwIm3DEnd();
            }
            used = 0;
        }
    }
    if (used && RwIm3DTransform(batch, used, NULL, rwIM3D_VERTEXUV))
    {
        RwIm3DRenderPrimitive(rwPRIMTYPETRILIST);
        RwIm3DEnd();
    }
}

void iRenderTrianglesImmediate(S32, S32 vertTypeSize, void* data, S32 dataSize,
                               U16* index, S32 indexSize)
{
    if (!data || dataSize <= 0 || vertTypeSize != sizeof(RwIm3DVertex)) return;
    if (indexSize < 0 || (indexSize && !index)) return;
    const RwIm3DVertex* vertices = (const RwIm3DVertex*)data;
#if defined(__PSP__) || defined(__mips__)
    if (indexSize > 0 && dataSize <= 480 &&
        psp_gu_draw_indexed_im3d(vertices, (unsigned)dataSize, index, (unsigned)indexSize))
    {
        return;
    }
#endif
    draw_triangles_expanded(vertices, dataSize, index, indexSize);
}

void iRenderFlush()
{
    if (gRenderBuffer.m_vertexCount > 0)
        iRenderTrianglesImmediate(gRenderBuffer.m_vertexType, gRenderBuffer.m_vertexTypeSize,
                                 gRenderBuffer.m_vertex, gRenderBuffer.m_vertexCount,
                                 gRenderBuffer.m_index, gRenderBuffer.m_indexCount);
    gRenderBuffer.m_vertexCount = gRenderBuffer.m_indexCount = 0;
}

static void flush_sprite_batch()
{
    if (gRenderBuffer.m_vertexCount <= 0)
    {
        gRenderBuffer.m_vertexCount = gRenderBuffer.m_indexCount = 0;
        return;
    }
#if defined(__PSP__) || defined(__mips__)
    if (psp_gu_draw_indexed_sprites(gRenderBuffer.m_vertex, gRenderBuffer.m_vertexCount))
    {
        gRenderBuffer.m_vertexCount = gRenderBuffer.m_indexCount = 0;
        return;
    }
    // psp_gu_draw_indexed_sprites already checked AABB/guardband; skip redundant
    // psp_gu_draw_indexed_im3d re-scan and go straight to clipped expansion.
    draw_triangles_expanded(gRenderBuffer.m_vertex, gRenderBuffer.m_vertexCount,
                            gRenderBuffer.m_index, gRenderBuffer.m_indexCount);
    gRenderBuffer.m_vertexCount = gRenderBuffer.m_indexCount = 0;
#else
    iRenderFlush();
#endif
}

void iParMgrInit()
{
    memset(&gRenderArr, 0, sizeof(gRenderArr));
    memset(&gRenderBuffer, 0, sizeof(gRenderBuffer));
    iRenderInit();
}

// PS2 leaves these manager hooks empty: xParSys drives update/render per group.
void iParMgrUpdate(F32)
{
}

void iParMgrRender()
{
}

void iRenderSetCameraViewMatrix(xMat4x3* m)
{
    if (m)
    {
        gRenderBuffer.m_camViewMatrix = *m;
#if defined(__PSP__) || defined(__mips__)
        s_par_cam_epoch = 0u;
        s_par_cam_ptr = NULL;
#endif
    }
    else if (globals.camera.lo_cam && RwCameraGetFrame(globals.camera.lo_cam))
    {
#if defined(__PSP__) || defined(__mips__)
        const unsigned int epoch = psp_gu_get_cull_epoch();
        if (epoch != 0u && epoch == s_par_cam_epoch && globals.camera.lo_cam == s_par_cam_ptr)
            return;
        s_par_cam_epoch = epoch;
        s_par_cam_ptr = globals.camera.lo_cam;
#endif
        gRenderBuffer.m_camViewMatrix = *(xMat4x3*)RwFrameGetLTM(RwCameraGetFrame(globals.camera.lo_cam));
    }
    else
    {
        xMat4x3Identity(&gRenderBuffer.m_camViewMatrix);
#if defined(__PSP__) || defined(__mips__)
        s_par_cam_epoch = 0u;
        s_par_cam_ptr = NULL;
#endif
    }
    xVec3Inv((xVec3*)&gRenderBuffer.m_camViewR, &gRenderBuffer.m_camViewMatrix.right);
    xVec3Inv((xVec3*)&gRenderBuffer.m_camViewU, &gRenderBuffer.m_camViewMatrix.up);
}

void iRenderPushQuadStreak(xPar* p, xParCmdTex* tex)
{
    void* vertices;
    U16* indices;
    static RxObjSpace3DVertex v3d[4];
    static U16 i3d[6] = { 0, 1, 2, 0, 2, 3 };

    vertices = v3d;
    indices = i3d;

    if (gRenderBuffer.m_indexCount + 6 > 960)
    {
        iRenderFlush();
    }

    if (gRenderBuffer.m_vertexCount + 4 > 480)
    {
        iRenderFlush();
    }

    U8 r = p->m_c[0];
    U8 g = p->m_c[1];
    U8 b = p->m_c[2];
    U8 a = p->m_c[3];
    F32 dx, dy, dz;
    F32 tx, ty, tz;
    F32 ax, ay, az;
    F32 px, py, pz;
    F32 size;

    px = p->m_pos.x;
    py = p->m_pos.y;
    pz = p->m_pos.z;
    tx = px - 5.0f * p->m_vel.x;
    ty = py - 5.0f * p->m_vel.y;
    tz = pz - 5.0f * p->m_vel.z;
    size = p->m_size;
    {
        float mx = 0.5f * (px + tx), my = 0.5f * (py + ty), mz = 0.5f * (pz + tz);
        float rad = 0.5f * (par_absf(px - tx) + par_absf(py - ty) + par_absf(pz - tz)) + par_absf(size) * 1.42f;
        if (!par_sphere_visible(mx, my, mz, rad)) return;
    }
    ax = tx;
    ay = ty;
    az = tz;
    dx = size * gRenderBuffer.m_camViewR.x;
    dy = size * gRenderBuffer.m_camViewR.y;
    dz = size * gRenderBuffer.m_camViewR.z;

    RwIm3DVertexSetRGBA(&v3d[0], r, g, b, a);
    RwIm3DVertexSetRGBA(&v3d[1], r, g, b, a);
    RwIm3DVertexSetRGBA(&v3d[2], r, g, b, a);
    RwIm3DVertexSetRGBA(&v3d[3], r, g, b, a);

    RwIm3DVertexSetPos(&v3d[0], px - dx, py - dy, pz - dz);

    tx -= dx;
    ty -= dy;
    tz -= dz;
    ax += dx;
    ay += dy;
    az += dz;

    RwIm3DVertexSetPos(&v3d[1], tx, ty, tz);

    RwIm3DVertexSetPos(&v3d[2], ax, ay, az);

    RwIm3DVertexSetPos(&v3d[3], px + dx, py + dy, pz + dz);

    if (tex != NULL)
    {
        F32 u1 = tex->x1 + p->m_texIdx[0] * tex->unit_width;
        F32 v1 = tex->y1 + p->m_texIdx[1] * tex->unit_height;
        F32 u2 = tex->x1 + (p->m_texIdx[0] + 1) * tex->unit_width;
        F32 v2 = tex->y1 + (p->m_texIdx[1] + 1) * tex->unit_height;

        v3d[0].u = u1;
        v3d[0].v = v2;
        v3d[1].u = u1;
        v3d[1].v = v1;
        v3d[2].u = u2;
        v3d[2].v = v1;
        v3d[3].u = u2;
        v3d[3].v = v2;
    }
    else
    {
        v3d[0].u = 0.0f;
        v3d[0].v = 1.0f;
        v3d[1].u = 0.0f;
        v3d[1].v = 0.0f;
        v3d[2].u = 1.0f;
        v3d[2].v = 0.0f;
        v3d[3].u = 1.0f;
        v3d[3].v = 1.0f;
    }

    U16* dst = &gRenderBuffer.m_index[gRenderBuffer.m_indexCount];
    dst[0] = gRenderBuffer.m_vertexCount + indices[0];
    dst[1] = gRenderBuffer.m_vertexCount + indices[1];
    dst[2] = gRenderBuffer.m_vertexCount + indices[2];
    dst[3] = gRenderBuffer.m_vertexCount + indices[3];
    dst[4] = gRenderBuffer.m_vertexCount + indices[4];
    dst[5] = gRenderBuffer.m_vertexCount + indices[5];

    memcpy((U8*)gRenderBuffer.m_vertex +
               gRenderBuffer.m_vertexTypeSize * gRenderBuffer.m_vertexCount,
           vertices, gRenderBuffer.m_vertexTypeSize * 4);

    gRenderBuffer.m_indexCount += 6;
    gRenderBuffer.m_vertexCount += 4;
}

static void iRenderPushFlat(xPar* p, xParCmdTex* tex)
{
    void* vertices;
    U16* indices;
    static RxObjSpace3DVertex v3d[4];
    static U16 i3d[6] = { 0, 1, 2, 0, 2, 3 };

    vertices = v3d;
    indices = i3d;

    if (gRenderBuffer.m_indexCount + 6 > 960)
    {
        iRenderFlush();
    }

    if (gRenderBuffer.m_vertexCount + 4 > 480)
    {
        iRenderFlush();
    }

    U8 r = p->m_c[0];
    U8 g = p->m_c[1];
    U8 b = p->m_c[2];
    U8 a = p->m_c[3];
    F32 size = 0.5f * p->m_size;
    if (!par_sphere_visible(p->m_pos.x, p->m_pos.y, p->m_pos.z, par_absf(size) * 1.42f))
    {
        return;
    }
    F32 zdx, zdz;
    F32 xdx, xdz;
    F32 px, py, pz;

    if (p->m_rotdeg[0])
    {
        F32 yaw = 6.2831855f * (p->m_rotdeg[0] / 255.0f);
        xMat3x3 groundmat;
        xMat3x3Euler(&groundmat, yaw, 0.0f, 0.0f);
        xdx = groundmat.right.x * size;
        xdz = groundmat.right.z * size;
        zdx = groundmat.at.x * size;
        zdz = groundmat.at.z * size;
    }
    else
    {
        xdx = size;
        xdz = 0.0f;
        zdx = 0.0f;
        zdz = size;
    }
    px = p->m_pos.x;
    py = p->m_pos.y;
    pz = p->m_pos.z;

    RwIm3DVertexSetRGBA(&v3d[0], r, g, b, a);
    RwIm3DVertexSetRGBA(&v3d[1], r, g, b, a);
    RwIm3DVertexSetRGBA(&v3d[2], r, g, b, a);
    RwIm3DVertexSetRGBA(&v3d[3], r, g, b, a);

    F32 mz = pz - xdz;
    F32 mx = px - xdx;
    F32 sx = px + xdx;
    F32 sz = pz + xdz;

    RwIm3DVertexSetPos(&v3d[0], mx - zdx, py, mz - zdz);
    RwIm3DVertexSetPos(&v3d[1], sx - zdx, py, sz - zdz);
    RwIm3DVertexSetPos(&v3d[2], zdx + sx, py, zdz + sz);
    RwIm3DVertexSetPos(&v3d[3], zdx + mx, py, zdz + mz);

    if (tex != NULL)
    {
        F32 u1 = tex->x1 + p->m_texIdx[0] * tex->unit_width;
        F32 v1 = tex->y1 + p->m_texIdx[1] * tex->unit_height;
        F32 u2 = tex->x1 + (p->m_texIdx[0] + 1) * tex->unit_width;
        F32 v2 = tex->y1 + (p->m_texIdx[1] + 1) * tex->unit_height;

        v3d[0].u = u1;
        v3d[0].v = v1;
        v3d[1].u = u2;
        v3d[1].v = v1;
        v3d[2].u = u2;
        v3d[2].v = v2;
        v3d[3].u = u1;
        v3d[3].v = v2;
    }
    else
    {
        v3d[0].u = 0.0f;
        v3d[0].v = 0.0f;
        v3d[1].u = 1.0f;
        v3d[1].v = 0.0f;
        v3d[2].u = 1.0f;
        v3d[2].v = 1.0f;
        v3d[3].u = 0.0f;
        v3d[3].v = 1.0f;
    }

    U16* dst = &gRenderBuffer.m_index[gRenderBuffer.m_indexCount];
    dst[0] = gRenderBuffer.m_vertexCount + indices[0];
    dst[1] = gRenderBuffer.m_vertexCount + indices[1];
    dst[2] = gRenderBuffer.m_vertexCount + indices[2];
    dst[3] = gRenderBuffer.m_vertexCount + indices[3];
    dst[4] = gRenderBuffer.m_vertexCount + indices[4];
    dst[5] = gRenderBuffer.m_vertexCount + indices[5];

    memcpy((U8*)gRenderBuffer.m_vertex +
               gRenderBuffer.m_vertexTypeSize * gRenderBuffer.m_vertexCount,
           vertices, gRenderBuffer.m_vertexTypeSize * 4);

    gRenderBuffer.m_indexCount += 6;
    gRenderBuffer.m_vertexCount += 4;
}

void iParMgrRenderParSys_QuadStreak(void* data, xParGroup* ps)
{
    if (!ps || !ps->m_root) return;
    xPar* idx = ps->m_root;
    RwTexture* texture;

    iRenderSetCameraViewMatrix(NULL);

    texture = ((zParSys*)data)->txtr_particle;
    RwRenderStateSet(rwRENDERSTATETEXTURERASTER, texture ? texture->raster : NULL);

    for (; idx != NULL; idx = idx->m_next)
    {
        iRenderPushQuadStreak(idx, ps->m_cmdTex);
    }
    iRenderFlush();
}


void iParMgrRenderParSys_Static(void*, xParGroup*)
{
}

void iParMgrRenderParSys_Flat(void* data, xParGroup* ps)
{
    if (!ps || !ps->m_root) return;
    xPar* idx = ps->m_root;
    RwTexture* texture;

    iRenderSetCameraViewMatrix(NULL);

    texture = ((zParSys*)data)->txtr_particle;
    RwRenderStateSet(rwRENDERSTATETEXTURERASTER, texture ? texture->raster : NULL);
    for (; idx != NULL; idx = idx->m_next)
    {
        iRenderPushFlat(idx, ps->m_cmdTex);
    }
    iRenderFlush();
}

namespace
{
    xVec3 streak_tail, streak_minus, streak_plus;
    inline void prepare_streak_vertices(const xPar* p, F32 length)
    {
        streak_tail = p->m_pos - p->m_vel * length;
        xVec3 width = *(xVec3*)&gRenderBuffer.m_camViewR * p->m_size;
        streak_minus = streak_tail - width;
        streak_plus = streak_tail + width;
    }
    inline void write_streak_vertices(RxObjSpace3DVertex* v, const xPar* p)
    {
        RwIm3DVertexSetPos(v, p->m_pos.x, p->m_pos.y, p->m_pos.z);
        RwIm3DVertexSetPos(v + 1, streak_minus.x, streak_minus.y, streak_minus.z);
        RwIm3DVertexSetPos(v + 2, streak_plus.x, streak_plus.y, streak_plus.z);
        for (S32 i = 0; i < 3; ++i)
            RwIm3DVertexSetRGBA(v + i, p->m_c[0], p->m_c[1], p->m_c[2], p->m_c[3]);
    }
}

void iParMgrRenderParSys_Streak(void* data, xParGroup* ps)
{
    if (!ps || !ps->m_root) return;
    xPar* idx = ps->m_root;
    zParSys* s;
    RwTexture* texture;
    RxObjSpace3DVertex* v3d;

    iRenderSetCameraViewMatrix(NULL);

    s = (zParSys*)data;

    texture = s->txtr_particle;
    RwRenderStateSet(rwRENDERSTATETEXTURERASTER, texture ? texture->raster : NULL);

    v3d = gRenderBuffer.m_vertex;

    for (; idx != NULL; idx = idx->m_next)
    {
        prepare_streak_vertices(idx, 5.0f);
        {
            float mx = 0.5f * (idx->m_pos.x + streak_tail.x);
            float my = 0.5f * (idx->m_pos.y + streak_tail.y);
            float mz = 0.5f * (idx->m_pos.z + streak_tail.z);
            float rad = 0.5f * (par_absf(idx->m_pos.x - streak_tail.x) +
                                par_absf(idx->m_pos.y - streak_tail.y) +
                                par_absf(idx->m_pos.z - streak_tail.z)) +
                        par_absf(idx->m_size) * 1.42f;
            if (!par_sphere_visible(mx, my, mz, rad)) continue;
        }
        write_streak_vertices(v3d, idx);

        v3d[0].u = 0.5f;
        v3d[0].v = 1.0f;
        v3d[1].u = 0.0f;
        v3d[1].v = 0.0f;
        v3d[2].u = 1.0f;
        v3d[2].v = 0.0f;

        v3d += 3;

        gRenderBuffer.m_vertexCount += 3;

        if (gRenderBuffer.m_vertexCount + 3 > 477)
        {
            iRenderFlush();
            v3d = gRenderBuffer.m_vertex;

        }
    }

    iRenderFlush();
}

void iParMgrRenderParSys_InvStreak(void* data, xParGroup* ps)
{
    if (!ps || !ps->m_root) return;
    xPar* idx = ps->m_root;
    zParSys* s;
    RwTexture* texture;
    RxObjSpace3DVertex* v3d;

    iRenderSetCameraViewMatrix(NULL);

    s = (zParSys*)data;

    texture = s->txtr_particle;
    RwRenderStateSet(rwRENDERSTATETEXTURERASTER, texture ? texture->raster : NULL);

    v3d = gRenderBuffer.m_vertex;

    for (; idx != NULL; idx = idx->m_next)
    {
        prepare_streak_vertices(idx, -5.0f);
        {
            float mx = 0.5f * (idx->m_pos.x + streak_tail.x);
            float my = 0.5f * (idx->m_pos.y + streak_tail.y);
            float mz = 0.5f * (idx->m_pos.z + streak_tail.z);
            float rad = 0.5f * (par_absf(idx->m_pos.x - streak_tail.x) +
                                par_absf(idx->m_pos.y - streak_tail.y) +
                                par_absf(idx->m_pos.z - streak_tail.z)) +
                        par_absf(idx->m_size) * 1.42f;
            if (!par_sphere_visible(mx, my, mz, rad)) continue;
        }
        write_streak_vertices(v3d, idx);

        v3d[0].u = 0.5f;
        v3d[0].v = 1.0f;
        v3d[1].u = 0.0f;
        v3d[1].v = 0.0f;
        v3d[2].u = 1.0f;
        v3d[2].v = 0.0f;

        v3d += 3;

        gRenderBuffer.m_vertexCount += 3;

        if (gRenderBuffer.m_vertexCount + 3 > 477)
        {
            iRenderFlush();
            v3d = gRenderBuffer.m_vertex;

        }
    }

    iRenderFlush();
}


namespace
{
    inline void ground_euler(xMat3x3* m, F32 yaw, F32 pitch, F32 roll)
    {
        xMat3x3Euler(m, yaw, pitch, roll);
    }
}

void iParMgrRenderParSys_Ground(void* data, xParGroup* ps)
{
    if (!ps || !ps->m_root) return;
    xPar* idx = ps->m_root;
    zParSys* s;
    RwTexture* texture;
    xParCmdTex* tex;
    static RxObjSpace3DVertex v3d[4];
    static U16 i3d[6] = { 0, 1, 2, 3, 0, 1 };

    iRenderSetCameraViewMatrix(NULL);

    s = (zParSys*)data;

    texture = s->txtr_particle;
    RwRenderStateSet(rwRENDERSTATETEXTURERASTER, texture ? texture->raster : NULL);


    for (; idx != NULL; idx = idx->m_next)
    {
        tex = ps->m_cmdTex;
        void* vertices = v3d;
        U16* indices = i3d;
        S32 vertexCount = 4;
        S32 indexCount = 6;

        if ((indexCount + gRenderBuffer.m_indexCount > 960) ||
            (vertexCount + gRenderBuffer.m_vertexCount > 480))
        {
            iRenderFlush();

        }

        F32 size = 0.5f * idx->m_size;
        if (!par_sphere_visible(idx->m_pos.x, idx->m_pos.y, idx->m_pos.z, par_absf(size) * 1.42f))
        {
            continue;
        }

        U8 r = idx->m_c[0];
        U8 g = idx->m_c[1];
        U8 b = idx->m_c[2];
        U8 a = idx->m_c[3];
        xVec3 vert[4];
        xVec3 zdir, xdir;
        if (idx->m_rotdeg[0] || idx->m_rotdeg[1] || idx->m_rotdeg[2])
        {
            xMat3x3 groundmat;
            F32 angx = idx->m_rotdeg[0] ? 6.2831855f * (idx->m_rotdeg[0] / 255.0f) : 0.0f;
            F32 angy = idx->m_rotdeg[1] ? 6.2831855f * (idx->m_rotdeg[1] / 255.0f) : 0.0f;
            F32 angz = idx->m_rotdeg[2] ? 6.2831855f * (idx->m_rotdeg[2] / 255.0f) : 0.0f;
            ground_euler(&groundmat, angx, angy, angz);
            zdir.x = groundmat.at.x * size; zdir.y = groundmat.at.y * size; zdir.z = groundmat.at.z * size;
            xdir.x = groundmat.right.x * size; xdir.y = groundmat.right.y * size; xdir.z = groundmat.right.z * size;
        }
        else
        {
            zdir.x = 0.0f; zdir.y = 0.0f; zdir.z = size;
            xdir.x = size; xdir.y = 0.0f; xdir.z = 0.0f;
        }
        xVec3 centre = { idx->m_pos.x, idx->m_pos.y, idx->m_pos.z };

        vert[0].x = centre.x - xdir.x - zdir.x;
        vert[0].y = centre.y - xdir.y - zdir.y;
        vert[0].z = centre.z - xdir.z - zdir.z;
        vert[1].x = zdir.x + (centre.x + xdir.x);
        vert[1].y = zdir.y + (centre.y + xdir.y);
        vert[1].z = zdir.z + (centre.z + xdir.z);
        vert[2].x = centre.x + xdir.x - zdir.x;
        vert[2].y = centre.y + xdir.y - zdir.y;
        vert[2].z = centre.z + xdir.z - zdir.z;
        vert[3].x = zdir.x + (centre.x - xdir.x);
        vert[3].y = zdir.y + (centre.y - xdir.y);
        vert[3].z = zdir.z + (centre.z - xdir.z);

        RwIm3DVertexSetRGBA(&v3d[0], r, g, b, a);
        RwIm3DVertexSetRGBA(&v3d[1], r, g, b, a);
        RwIm3DVertexSetRGBA(&v3d[2], r, g, b, a);
        RwIm3DVertexSetRGBA(&v3d[3], r, g, b, a);
        RwIm3DVertexSetPos(&v3d[0], vert[0].x, vert[0].y, vert[0].z);
        RwIm3DVertexSetPos(&v3d[1], vert[1].x, vert[1].y, vert[1].z);
        RwIm3DVertexSetPos(&v3d[2], vert[2].x, vert[2].y, vert[2].z);
        RwIm3DVertexSetPos(&v3d[3], vert[3].x, vert[3].y, vert[3].z);

        if (tex != NULL)
        {
            F32 u1 = tex->x1 + idx->m_texIdx[0] * tex->unit_width;
            F32 v1 = tex->y1 + idx->m_texIdx[1] * tex->unit_height;
            F32 u2 = tex->x1 + (idx->m_texIdx[0] + 1) * tex->unit_width;
            F32 v2 = tex->y1 + (idx->m_texIdx[1] + 1) * tex->unit_height;

            v3d[0].u = u1;
            v3d[0].v = v1;
            v3d[1].u = u2;
            v3d[2].u = u2;
            v3d[1].v = v2;
            v3d[2].v = v1;
            v3d[3].u = u1;
            v3d[3].v = v2;
        }
        else
        {
            v3d[0].u = 0.0f;
            v3d[0].v = 0.0f;
            v3d[1].u = 1.0f;
            v3d[1].v = 1.0f;
            v3d[2].u = 1.0f;
            v3d[2].v = 0.0f;
            v3d[3].u = 0.0f;
            v3d[3].v = 1.0f;
        }

        U16* src = indices;
        U16* dst = &gRenderBuffer.m_index[gRenderBuffer.m_indexCount];
        for (S32 i = 0; i < indexCount; i++)
        {
            *dst++ = gRenderBuffer.m_vertexCount + *src++;
        }
        memcpy((U8*)gRenderBuffer.m_vertex +
                   gRenderBuffer.m_vertexTypeSize * gRenderBuffer.m_vertexCount,
               vertices, gRenderBuffer.m_vertexTypeSize * vertexCount);
        gRenderBuffer.m_indexCount += indexCount;
        gRenderBuffer.m_vertexCount += vertexCount;
    }

    iRenderFlush();
}


namespace
{
    xVec3 sprite_corner[4];
    inline void prepare_sprite_vertices(const xPar* p, const xVec3& centre, U32& color)
    {
        xVec3 right = *(xVec3*)&gRenderBuffer.m_camViewR * (0.5f * p->m_size);
        xVec3 up = *(xVec3*)&gRenderBuffer.m_camViewU * (0.5f * p->m_size);
        sprite_corner[0] = centre - up - right;
        sprite_corner[1] = centre + up + right;
        sprite_corner[2] = centre - up + right;
        sprite_corner[3] = centre + up - right;
        memcpy(&color, p->m_c, sizeof(color));
    }
    inline void write_sprite_vertices(RxObjSpace3DVertex* v, U32 color)
    {
        U8 rgba[4];
        memcpy(rgba, &color, sizeof(color));
        for (S32 i = 0; i < 4; ++i)
        {
            RwIm3DVertexSetPos(v + i, sprite_corner[i].x, sprite_corner[i].y, sprite_corner[i].z);
            RwIm3DVertexSetRGBA(v + i, rgba[0], rgba[1], rgba[2], rgba[3]);
        }
    }
}

void iParMgrRenderParSys_Sprite(void* data, xParGroup* ps)
{
    if (!ps || !ps->m_root) return;
    xPar* idx = ps->m_root;
    zParSys* s;
    RwTexture* texture;
    S32 indexCount;
    S32 vertexCount;
    U16* i3d;
    RxObjSpace3DVertex* v3d;
    xParCmdTex* tex;
    U32 pivot;

    iRenderSetCameraViewMatrix(NULL);

    s = (zParSys*)data;

    texture = s->txtr_particle;
    RwRenderStateSet(rwRENDERSTATETEXTURERASTER, texture ? texture->raster : NULL);

    tex = ps->m_cmdTex;

    indexCount = 0;
    vertexCount = 0;
    i3d = gRenderBuffer.m_index;
    v3d = gRenderBuffer.m_vertex;
    pivot = s->tasset->parFlags;

    xVec3 offset = {};
    if (pivot & 0x8)
    {
        offset += *(xVec3*)&gRenderBuffer.m_camViewR * 0.5f;
    }
    else if (pivot & 0x20)
    {
        offset -= *(xVec3*)&gRenderBuffer.m_camViewR * 0.5f;
    }
    if (pivot & 0x10)
    {
        offset += *(xVec3*)&gRenderBuffer.m_camViewU * 0.5f;
    }
    else if (pivot & 0x40)
    {
        offset -= *(xVec3*)&gRenderBuffer.m_camViewU * 0.5f;
    }


    while (idx != NULL)
    {
        xPar* p = idx;
        idx = idx->m_next;

        // Apply PS2's pivot to a local centre; rendering must not round-trip
        // the simulation position through float addition/subtraction.
        xVec3 centre = p->m_pos;
        if (pivot & 0x78) centre += offset * p->m_size;
        if (!par_sphere_visible(centre.x, centre.y, centre.z, par_absf(p->m_size) * 0.71f))
        {
            continue;
        }
        U32 color;
        prepare_sprite_vertices(p, centre, color);
        {
            write_sprite_vertices(v3d, color);

            if (tex != NULL)
            {
                F32 u1 = tex->x1 + p->m_texIdx[0] * tex->unit_width;
                F32 v1 = tex->y1 + p->m_texIdx[1] * tex->unit_height;
                F32 u2 = tex->x1 + (p->m_texIdx[0] + 1) * tex->unit_width;
                F32 v2 = tex->y1 + (p->m_texIdx[1] + 1) * tex->unit_height;

                v3d[0].u = u1;
                v3d[0].v = v1;
                v3d[1].u = u2;
                v3d[1].v = v2;
                v3d[2].u = u2;
                v3d[2].v = v1;
                v3d[3].u = u1;
                v3d[3].v = v2;
            }
            else
            {
                v3d[0].u = 0.0f;
                v3d[0].v = 0.0f;
                v3d[1].u = 1.0f;
                v3d[1].v = 1.0f;
                v3d[2].u = 1.0f;
                v3d[2].v = 0.0f;
                v3d[3].u = 0.0f;
                v3d[3].v = 1.0f;
            }

            i3d[0] = vertexCount;
            i3d[1] = vertexCount + 1;
            i3d[2] = vertexCount + 2;
            i3d[3] = vertexCount + 3;
            i3d[4] = vertexCount;
            i3d[5] = vertexCount + 1;

            i3d += 6;
            v3d += 4;
            indexCount += 6;
            vertexCount += 4;

            if ((indexCount > 960 - 6) || (vertexCount > 480 - 4))
            {
                gRenderBuffer.m_indexCount = indexCount;
                gRenderBuffer.m_vertexCount = vertexCount;
                v3d = gRenderBuffer.m_vertex;
                i3d = gRenderBuffer.m_index;
                flush_sprite_batch();
                indexCount = 0;
                vertexCount = 0;

            }
        }
    }

    gRenderBuffer.m_indexCount = indexCount;
    gRenderBuffer.m_vertexCount = vertexCount;
    flush_sprite_batch();
}
