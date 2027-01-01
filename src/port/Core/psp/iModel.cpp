#include "iModel.h"
#include "psp_cull_cache.h"
#include "psp_model_render2d.h"
#include "psp_anim_fast.h"
#include "psp_vfpu.h"
#include "rw_psp_internal.h"
#include "xMath3.h"
#include "xModel.h"

extern "C" {
#include "platform.h"
}

#include <math.h>
#include <string.h>

namespace
{
const U32 kMaxClumpAtomics = 256;
const int kMaxDirLights = 4;
const U32 kMaxSavedMaterials = 64;

U32 s_last_atomic_count = 0;
RpAtomic* s_last_atomic_list[kMaxClumpAtomics];
RpLight* s_empty_dir_lights[kMaxDirLights] = { NULL, NULL, NULL, NULL };
RwFrame* s_empty_dir_frames[kMaxDirLights] = { NULL, NULL, NULL, NULL };
RpLight* s_empty_ambient_light = NULL;

RwRGBA s_mat_color[kMaxSavedMaterials];
RwTexture* s_mat_texture[kMaxSavedMaterials];
U8 s_mat_alpha[kMaxSavedMaterials];
U32 s_mat_idx = 0;
U32 s_mat_flags = 0;
RpAtomic* s_last_material = NULL;

RwMatrix s_skin_catmat[64];
PspModelCullCache s_cull_cache = {};
const RpAtomic* s_bucket_orig_model = NULL;
const RpAtomic* s_fast_cull_model = NULL;
const RwMatrixTag* s_fast_cull_mat = NULL;
RwMatrixTag s_fast_cull_mat_copy = {};
uint32_t s_fast_cull_epoch = 0;
int s_fast_cull_pre_cls = -1;
const RpAtomic* s_seeded_model = NULL;
const RwMatrixTag* s_seeded_mat = NULL;
uint32_t s_seeded_epoch = 0;
int s_seeded_cls = -1;
RwSphere s_seeded_sph = {};

static inline bool fast_cull_mat_equal(const RwMatrixTag* a, const RwMatrixTag& b)
{
    return a &&
           a->right.x == b.right.x && a->right.y == b.right.y && a->right.z == b.right.z &&
           a->up.x    == b.up.x    && a->up.y    == b.up.y    && a->up.z    == b.up.z    &&
           a->at.x    == b.at.x    && a->at.y    == b.at.y    && a->at.z    == b.at.z    &&
           a->pos.x   == b.pos.x   && a->pos.y   == b.pos.y   && a->pos.z   == b.pos.z;
}

RwFrame* find_child_hierarchy_cb(RwFrame* frame, void* data)
{
    RpHAnimHierarchy* h = RpHAnimFrameGetHierarchy(frame);
    if (h)
    {
        *(RpHAnimHierarchy**)data = h;
        return NULL;
    }
    RwFrameForAllChildren(frame, find_child_hierarchy_cb, data);
    return (*(RpHAnimHierarchy**)data) ? NULL : frame;
}

RpHAnimHierarchy* get_atomic_hierarchy(RpAtomic* atomic)
{
    if (!atomic || !atomic->object.object.parent) return NULL;
    RwFrame* frame = (RwFrame*)atomic->object.object.parent;
    RpHAnimHierarchy* h = RpHAnimFrameGetHierarchy(frame);
    if (h) return h;
    find_child_hierarchy_cb(frame, &h);
    if (!h)
    {
        RwFrame* root = RwFrameGetRoot(frame);
        if (root && root != frame)
        {
            find_child_hierarchy_cb(root, &h);
        }
    }
    return h;
}

RpAtomic* setup_atomic_cb(RpAtomic* model, void*)
{
    if (!model) return NULL;
    RpGeometry* geom = model->geometry;
    if (geom)
    {
        RpSkin* skin = RpSkinGeometryGetSkin(geom);
        RpHAnimHierarchy* h = get_atomic_hierarchy(model);
        if (skin && !h)
        {
            h = RpHAnimHierarchyCreate((RwInt32)RpSkinGetNumBones(skin), NULL, NULL,
                                       rpHANIMHIERARCHYLOCALSPACEMATRICES, 0x24);
            if (h && model->object.object.parent)
            {
                RpHAnimFrameSetHierarchy((RwFrame*)model->object.object.parent, h);
            }
        }
        if (h && skin)
        {
            RpSkinAtomicSetHAnimHierarchy(model, h);
        }
        if (h)
        {
            h->flags = 0x4000;
        }
    }

    if (s_last_atomic_count < kMaxClumpAtomics)
    {
        s_last_atomic_list[s_last_atomic_count++] = model;
    }
    return model;
}

RpAtomic* next_atomic_cb(RpAtomic* atomic, void* data)
{
    RpAtomic** state = (RpAtomic**)data;
    if (*state == atomic)
    {
        *state = NULL;
    }
    else if (*state == NULL)
    {
        *state = atomic;
        return NULL;
    }
    return atomic;
}

RpMaterial* set_mat_texture_cb(RpMaterial* material, void* data)
{
    if (!material) return NULL;
    if (s_mat_idx < kMaxSavedMaterials && !(s_mat_flags & 0x4U))
    {
        s_mat_texture[s_mat_idx] = material->texture;
    }
    s_mat_idx++;
    RpMaterialSetTexture(material, (RwTexture*)data);
    return material;
}

RpMaterial* set_mat_alpha_cb(RpMaterial* material, void* data)
{
    if (!material || !data) return material;
    const RwRGBA* col = RpMaterialGetColor(material);
    if (s_mat_idx < kMaxSavedMaterials && !(s_mat_flags & 0x1U))
    {
        s_mat_alpha[s_mat_idx] = col->alpha;
    }
    s_mat_idx++;
    RwRGBA new_col = *col;
    new_col.alpha = *(U8*)data;
    RpMaterialSetColor(material, &new_col);
    return material;
}

struct MatMulParams
{
    F32 rm, gm, bm;
};

RpMaterial* mul_mat_color_cb(RpMaterial* material, void* data)
{
    if (!material || !data) return material;
    const RwRGBA* rw_col = RpMaterialGetColor(material);
    RwRGBA col = *rw_col;
    if (s_mat_idx < kMaxSavedMaterials && !(s_mat_flags & 0x2U))
    {
        s_mat_color[s_mat_idx] = col;
    }
    s_mat_idx++;

    const MatMulParams* p = (const MatMulParams*)data;
    F32 rf = (F32)col.red * p->rm;
    F32 gf = (F32)col.green * p->gm;
    F32 bf = (F32)col.blue * p->bm;
    if (rf < 0.0f) rf = 0.0f; else if (rf > 255.0f) rf = 255.0f;
    if (gf < 0.0f) gf = 0.0f; else if (gf > 255.0f) gf = 255.0f;
    if (bf < 0.0f) bf = 0.0f; else if (bf > 255.0f) bf = 255.0f;
    col.red = (RwUInt8)rf;
    col.green = (RwUInt8)gf;
    col.blue = (RwUInt8)bf;
    RpMaterialSetColor(material, &col);
    return material;
}

RpMaterial* reset_mat_cb(RpMaterial* material, void*)
{
    if (!material) return NULL;
    if (s_mat_idx < kMaxSavedMaterials)
    {
        if ((s_mat_flags & 0x3U) == 0x3U)
        {
            RwRGBA new_col = s_mat_color[s_mat_idx];
            new_col.alpha = s_mat_alpha[s_mat_idx];
            RpMaterialSetColor(material, &new_col);
        }
        else
        {
            if (s_mat_flags & 0x2U)
            {
                RwRGBA new_col = s_mat_color[s_mat_idx];
                new_col.alpha = RpMaterialGetColor(material)->alpha;
                RpMaterialSetColor(material, &new_col);
            }
            if (s_mat_flags & 0x1U)
            {
                RwRGBA new_col = *RpMaterialGetColor(material);
                new_col.alpha = s_mat_alpha[s_mat_idx];
                RpMaterialSetColor(material, &new_col);
            }
        }
        if (s_mat_flags & 0x4U)
        {
            RpMaterialSetTexture(material, s_mat_texture[s_mat_idx]);
        }
    }
    s_mat_idx++;
    return material;
}

void skin_xform(xVec3* dest, const xVec3* vert, const RwMatrix* mat, const RwMatrix* skinmat,
                const F32* wt, const U32* idx, U32 count, U32 num_bones)
{
    if (!dest || !vert || !mat || !skinmat || !wt || !idx || count == 0 || num_bones == 0) return;
    if (num_bones > 64) num_bones = 64;

    U32 catMatFlags[2] = { 0, 0 };
    RwMatrix* catmat = s_skin_catmat;
    const RwMatrix* rootmat = mat;
    const RwMatrix* bone_mats = mat + 1;

    while (count != 0)
    {
        U32 packed = *idx;
        for (U32 i = 0; i < 4; ++i)
        {
            U32 midx = (packed >> (i * 8)) & 0xFFU;
            if (midx >= num_bones) midx = 0;
            if (!(catMatFlags[midx >> 5] & (1U << (midx & 31))))
            {
                xMat4x3Mul((xMat4x3*)(catmat + midx), (const xMat4x3*)(skinmat + midx),
                           (const xMat4x3*)(bone_mats + midx));
                catMatFlags[midx >> 5] |= (1U << (midx & 31));
            }
        }

        xVec3 accumV = { 0.0f, 0.0f, 0.0f };
        const F32* fwt = wt;
        U32 wtidx = packed;
        U32 maxwt = 4;
        while (*fwt && maxwt)
        {
            U32 midx = wtidx & 0xFFU;
            if (midx >= num_bones) midx = 0;
            const RwMatrix* pMatrix = catmat + midx;
            wtidx >>= 8;

            accumV.x += *fwt * (pMatrix->right.x * vert->x + pMatrix->up.x * vert->y +
                                pMatrix->at.x * vert->z + pMatrix->pos.x);
            accumV.y += *fwt * (pMatrix->right.y * vert->x + pMatrix->up.y * vert->y +
                                pMatrix->at.y * vert->z + pMatrix->pos.y);
            accumV.z += *fwt * (pMatrix->right.z * vert->x + pMatrix->up.z * vert->y +
                                pMatrix->at.z * vert->z + pMatrix->pos.z);
            fwt++;
            maxwt--;
        }

        dest->x = rootmat->right.x * accumV.x + rootmat->up.x * accumV.y +
                  rootmat->at.x * accumV.z + rootmat->pos.x;
        dest->y = rootmat->right.y * accumV.x + rootmat->up.y * accumV.y +
                  rootmat->at.y * accumV.z + rootmat->pos.y;
        dest->z = rootmat->right.z * accumV.x + rootmat->up.z * accumV.y +
                  rootmat->at.z * accumV.z + rootmat->pos.z;

        vert++;
        idx++;
        wt += 4;
        count--;
        dest++;
    }
}

void skin_normals(xVec3* dest, const xVec3* normal, const RwMatrix* mat, const RwMatrix* skinmat,
                  const F32* wt, const U32* idx, U32 count, U32 num_bones)
{
    if (!dest || !normal || !mat || !skinmat || !wt || !idx || count == 0 || num_bones == 0) return;
    if (num_bones > 64) num_bones = 64;

    U32 catMatFlags[2] = { 0, 0 };
    RwMatrix* catmat = s_skin_catmat;
    const RwMatrix* rootmat = mat;
    const RwMatrix* bone_mats = mat + 1;

    while (count != 0)
    {
        U32 packed = *idx;
        for (U32 i = 0; i < 4; ++i)
        {
            U32 midx = (packed >> (i * 8)) & 0xFFU;
            if (midx >= num_bones) midx = 0;
            if (!(catMatFlags[midx >> 5] & (1U << (midx & 31))))
            {
                RwMatrix* cm = catmat + midx;
                xMat3x3Mul((xMat3x3*)cm, (const xMat3x3*)(skinmat + midx),
                           (const xMat3x3*)(bone_mats + midx));
                xMat3x3Normalize((xMat3x3*)cm, (xMat3x3*)cm);
                catMatFlags[midx >> 5] |= (1U << (midx & 31));
            }
        }

        xVec3 accumV = { 0.0f, 0.0f, 0.0f };
        const F32* fwt = wt;
        U32 wtidx = packed;
        U32 maxwt = 4;
        while (*fwt && maxwt)
        {
            U32 midx = wtidx & 0xFFU;
            if (midx >= num_bones) midx = 0;
            const RwMatrix* pMatrix = catmat + midx;
            wtidx >>= 8;

            accumV.x += *fwt * (pMatrix->right.x * normal->x + pMatrix->up.x * normal->y +
                                pMatrix->at.x * normal->z);
            accumV.y += *fwt * (pMatrix->right.y * normal->x + pMatrix->up.y * normal->y +
                                pMatrix->at.y * normal->z);
            accumV.z += *fwt * (pMatrix->right.z * normal->x + pMatrix->up.z * normal->y +
                                pMatrix->at.z * normal->z);
            fwt++;
            maxwt--;
        }

        dest->x = rootmat->right.x * accumV.x + rootmat->up.x * accumV.y +
                  rootmat->at.x * accumV.z;
        dest->y = rootmat->right.y * accumV.x + rootmat->up.y * accumV.y +
                  rootmat->at.y * accumV.z;
        dest->z = rootmat->right.z * accumV.x + rootmat->up.z * accumV.y +
                  rootmat->at.z * accumV.z;

        normal++;
        idx++;
        wt += 4;
        count--;
        dest++;
    }
}

U32 model_tag_internal(xModelTag* tag, RpAtomic* model, F32 x, F32 y, F32 z, S32 closeV)
{
    if (!model || !model->geometry || !model->geometry->morphTarget)
    {
        if (tag) memset(tag, 0, sizeof(*tag));
        return 0;
    }

    RpGeometry* geom = RpAtomicGetGeometry(model);
    RwV3d* vert = geom->morphTarget[0].verts;
    S32 numV = geom->numVertices;
    if (!vert || numV <= 0)
    {
        if (tag)
        {
            memset(tag, 0, sizeof(*tag));
            tag->v.x = x;
            tag->v.y = y;
            tag->v.z = z;
        }
        return 0;
    }

    if (closeV < 0 || closeV >= numV)
    {
        F32 closeDistSqr = 1.0e9f;
        closeV = 0;
        for (S32 v = 0; v < numV; ++v)
        {
            F32 dx = vert[v].x - x;
            F32 dy = vert[v].y - y;
            F32 dz = vert[v].z - z;
            F32 distSqr = dx * dx + dy * dy + dz * dz;
            if (distSqr < closeDistSqr)
            {
                closeV = v;
                closeDistSqr = distSqr;
            }
        }
        if (tag)
        {
            tag->v.x = x;
            tag->v.y = y;
            tag->v.z = z;
        }
    }
    else if (tag)
    {
        tag->v.x = vert[closeV].x;
        tag->v.y = vert[closeV].y;
        tag->v.z = vert[closeV].z;
    }

    if (tag)
    {
        RpSkin* skin = RpSkinGeometryGetSkin(geom);
        const RwMatrixWeights* weights = skin ? RpSkinGetVertexBoneWeights(skin) : NULL;
        const RwUInt32* indices = skin ? RpSkinGetVertexBoneIndices(skin) : NULL;
        if (skin && weights && indices && (U32)closeV < skin->numVertices)
        {
            const RwMatrixWeights* wt = weights + closeV;
            tag->matidx = indices[closeV];
            tag->wt[0] = wt->w0;
            tag->wt[1] = wt->w1;
            tag->wt[2] = wt->w2;
            tag->wt[3] = wt->w3;
        }
        else
        {
            tag->matidx = 0;
            tag->wt[0] = 0.0f;
            tag->wt[1] = 0.0f;
            tag->wt[2] = 0.0f;
            tag->wt[3] = 0.0f;
        }
    }

    return (U32)closeV;
}

void quat_to_rwmat(xQuat* q, xVec3* a, RwMatrixTag* t)
{
    q->s = -q->s;
    xQuatToMat(q, (xMat3x3*)t);
    q->s = -q->s;
    t->pos.x = a->x;
    t->pos.y = a->y;
    t->pos.z = a->z;
    t->flags = 0;
    t->pad1 = 0;
    t->pad2 = 0;
    t->pad3 = 0;
}

} // namespace

extern "C" void iModelShutdown(void)
{
    for (int i = 0; i < kMaxDirLights; ++i)
    {
        if (s_empty_dir_lights[i])
        {
            RpLightDestroy(s_empty_dir_lights[i]);
            s_empty_dir_lights[i] = NULL;
        }
        if (s_empty_dir_frames[i])
        {
            RwFrameDestroy(s_empty_dir_frames[i]);
            s_empty_dir_frames[i] = NULL;
        }
    }
    if (s_empty_ambient_light)
    {
        RpLightDestroy(s_empty_ambient_light);
        s_empty_ambient_light = NULL;
    }
}

void iModelInit()
{
    RwRGBAReal black = { 0.0f, 0.0f, 0.0f, 0.0f };
    if (s_empty_dir_lights[0] == NULL)
    {
        for (int i = 0; i < kMaxDirLights; ++i)
        {
            s_empty_dir_lights[i] = RpLightCreate(rpLIGHTDIRECTIONAL);
            RpLightSetColor(s_empty_dir_lights[i], &black);
            s_empty_dir_frames[i] = RwFrameCreate();
            _rwObjectHasFrameSetFrame(s_empty_dir_lights[i], s_empty_dir_frames[i]);
        }
        s_empty_ambient_light = RpLightCreate(rpLIGHTAMBIENT);
        RpLightSetColor(s_empty_ambient_light, &black);
    }
}

RpAtomic* iModelFileNew(void* buffer, U32 size)
{
    if (!buffer || size == 0) return NULL;
    RwMemory rwmem;
    rwmem.start = (RwUInt8*)buffer;
    rwmem.length = size;

    RwStream* stream = RwStreamOpen(rwSTREAMMEMORY, rwSTREAMREAD, &rwmem);
    if (!stream) return NULL;

    if (!RwStreamFindChunk(stream, rwID_CLUMP, NULL, NULL))
    {
        RwStreamClose(stream, NULL);
        return NULL;
    }

    RpClump* clump = RpClumpStreamRead(stream);
    RwStreamClose(stream, NULL);
    if (!clump) return NULL;

    s_last_atomic_count = 0;
    RpClumpForAllAtomics(clump, setup_atomic_cb, NULL);
    if (s_last_atomic_count == 0)
    {
        RpClumpDestroy(clump);
        return NULL;
    }

    if (s_last_atomic_count > 1)
    {
        F32 maxRadius = -1.0f;
        U32 maxIndex = 0;
        for (U32 i = 0; i < s_last_atomic_count; ++i)
        {
            if (s_last_atomic_list[i]->boundingSphere.radius > maxRadius)
            {
                maxRadius = s_last_atomic_list[i]->boundingSphere.radius;
                maxIndex = i;
            }
        }
        for (U32 i = 0; i < s_last_atomic_count; ++i)
        {
            if (i != maxIndex)
            {
                F32 dx = s_last_atomic_list[i]->boundingSphere.center.x - s_last_atomic_list[maxIndex]->boundingSphere.center.x;
                F32 dy = s_last_atomic_list[i]->boundingSphere.center.y - s_last_atomic_list[maxIndex]->boundingSphere.center.y;
                F32 dz = s_last_atomic_list[i]->boundingSphere.center.z - s_last_atomic_list[maxIndex]->boundingSphere.center.z;
                F32 testRadius = sqrtf(dx * dx + dy * dy + dz * dz) + s_last_atomic_list[i]->boundingSphere.radius;
                if (testRadius > maxRadius) maxRadius = testRadius;
            }
        }
        maxRadius *= 1.05f;
        for (U32 i = 0; i < s_last_atomic_count; ++i)
        {
            if (i != maxIndex)
            {
                s_last_atomic_list[i]->boundingSphere.center = s_last_atomic_list[maxIndex]->boundingSphere.center;
            }
            s_last_atomic_list[i]->boundingSphere.radius = maxRadius;
            s_last_atomic_list[i]->interpolator.flags &= ~2;
        }
    }

    return s_last_atomic_list[0];
}

void iModelUnload(RpAtomic* userdata)
{
    if (!userdata) return;
    RpClump* clump = userdata->clump;
    if (clump)
    {
        // RpClumpDestroy owns both atomics and frames in PspClumpWrap.
        RpClumpDestroy(clump);
    }
    else
    {
        RpAtomicDestroy(userdata);
    }
}

RpAtomic* iModelFile_RWMultiAtomic(RpAtomic* model)
{
    if (!model || !model->clump) return NULL;
    RpAtomic* nextModel = model;
    RpClumpForAllAtomics(model->clump, next_atomic_cb, &nextModel);
    return (nextModel == model) ? NULL : nextModel;
}

U32 iModelNumBones(RpAtomic* model)
{
    if (!model) return 0;
    RpHAnimHierarchy* h = get_atomic_hierarchy(model);
    if (h) return (U32)h->numNodes;
    if (model->geometry)
    {
        RpSkin* skin = RpSkinGeometryGetSkin(model->geometry);
        if (skin) return RpSkinGetNumBones(skin);
    }
    return 0;
}

S32 iModelCull(RpAtomic* model, RwMatrixTag* mat)
{
    const RpAtomic* orig_model = s_bucket_orig_model;
    s_bucket_orig_model = NULL;
    if (!model) return 0;

    RwCamera* cam = RwCameraGetCurrentCamera();
    const uint32_t epoch = cam ? psp_gu_get_cull_epoch() : 0u;
    const float px = mat ? mat->pos.x : 0.0f;
    const float py = mat ? mat->pos.y : 0.0f;
    const float pz = mat ? mat->pos.z : 0.0f;
    uint32_t rhash = 0u;

    if (__builtin_expect(s_seeded_model != NULL, 0))
    {
        const bool match = (model == s_seeded_model && mat == s_seeded_mat);
        s_seeded_model = NULL;
        if (match && cam && epoch != 0u && epoch == s_seeded_epoch)
        {
            model->worldBoundingSphere = s_seeded_sph;
            const int cr = s_seeded_cls ? PSP_CULL_INSIDE : PSP_CULL_BOUNDARY;
            rhash = mat
                ? PspModelCullCache::hash_rot3x3(
                      mat->right.x, mat->up.y, mat->at.z,
                      mat->right.y, mat->right.z, mat->up.x,
                      mat->up.z, mat->at.x, mat->at.y)
                : PspModelCullCache::hash_rot3x3(1.0f, 1.0f, 1.0f);
            PspCullCacheSphere cs = { s_seeded_sph.center.x, s_seeded_sph.center.y, s_seeded_sph.center.z, s_seeded_sph.radius };
            s_cull_cache.store_hashed(epoch, cam, model, mat, rhash, px, py, pz, cr, cs);
            s_fast_cull_model = model;
            s_fast_cull_mat = mat;
            if (mat) s_fast_cull_mat_copy = *mat;
            s_fast_cull_epoch = epoch;
            s_fast_cull_pre_cls = s_seeded_cls;
            return 0;
        }
    }

    if (cam && epoch != 0u)
    {
        rhash = mat
            ? PspModelCullCache::hash_rot3x3(
                  mat->right.x, mat->up.y, mat->at.z,
                  mat->right.y, mat->right.z, mat->up.x,
                  mat->up.z, mat->at.x, mat->at.y)
            : PspModelCullCache::hash_rot3x3(1.0f, 1.0f, 1.0f);
        int cached_fr = 0;
        PspCullCacheSphere cached_sph;
        // Bucket render calls pass the original atomic (cached during xModelBucket_Add);
        // probe it first to avoid a guaranteed miss on the duplicated bucket atomic.
        const RpAtomic* first_key = (orig_model && orig_model != model) ? orig_model : model;
        const RpAtomic* second_key = (orig_model && orig_model != model) ? model : NULL;
        if (s_cull_cache.lookup_hashed(epoch, cam, first_key, mat, rhash, px, py, pz, cached_fr, cached_sph) ||
            (second_key && s_cull_cache.lookup_hashed(epoch, cam, second_key, mat, rhash, px, py, pz, cached_fr, cached_sph)))
        {
            model->worldBoundingSphere.center.x = cached_sph.cx;
            model->worldBoundingSphere.center.y = cached_sph.cy;
            model->worldBoundingSphere.center.z = cached_sph.cz;
            model->worldBoundingSphere.radius = cached_sph.r;
            if (cached_fr != PSP_CULL_OUTSIDE)
            {
                s_fast_cull_model = model;
                s_fast_cull_mat = mat;
                if (mat) s_fast_cull_mat_copy = *mat;
                s_fast_cull_epoch = epoch;
                s_fast_cull_pre_cls = (cached_fr == PSP_CULL_INSIDE) ? 1 : 0;
            }
            return (cached_fr == PSP_CULL_OUTSIDE) ? 1 : 0;
        }
    }

    RwSphere sph = model->boundingSphere;
    if (mat &&
        !(mat->pos.x == 0.0f && mat->pos.y == 0.0f && mat->pos.z == 0.0f &&
          mat->right.x == 1.0f && mat->right.y == 0.0f && mat->right.z == 0.0f &&
          mat->up.x == 0.0f && mat->up.y == 1.0f && mat->up.z == 0.0f &&
          mat->at.x == 0.0f && mat->at.y == 0.0f && mat->at.z == 1.0f))
    {
        RwV3d c = sph.center;
        sph.center.x = c.x * mat->right.x + c.y * mat->up.x + c.z * mat->at.x + mat->pos.x;
        sph.center.y = c.x * mat->right.y + c.y * mat->up.y + c.z * mat->at.y + mat->pos.y;
        sph.center.z = c.x * mat->right.z + c.y * mat->up.z + c.z * mat->at.z + mat->pos.z;
        F32 sx = mat->right.x * mat->right.x + mat->right.y * mat->right.y + mat->right.z * mat->right.z;
        F32 sy = mat->up.x * mat->up.x + mat->up.y * mat->up.y + mat->up.z * mat->up.z;
        F32 sz = mat->at.x * mat->at.x + mat->at.y * mat->at.y + mat->at.z * mat->at.z;
        F32 smax = sx > sy ? (sx > sz ? sx : sz) : (sy > sz ? sy : sz);
        if (smax > 0.0f && fabsf(smax - 1.0f) > 1e-3f) sph.radius *= sqrtf(smax);
    }
    // zEntSimpleObj_MgrInit calls iModelCull (often with cam == NULL) specifically to
    // populate model->worldBoundingSphere for managed simple-object culling.
    model->worldBoundingSphere = sph;

    if (!cam) return 1;
    if (sph.radius <= 0.0f) return 0;
    RwFrustumTestResult fr = RwCameraFrustumTestSphere(cam, &sph);
    if (epoch != 0u)
    {
        const int cr = (fr == rwSPHEREOUTSIDE) ? PSP_CULL_OUTSIDE
                                               : ((fr == rwSPHEREINSIDE) ? PSP_CULL_INSIDE : PSP_CULL_BOUNDARY);
        PspCullCacheSphere cs = { sph.center.x, sph.center.y, sph.center.z, sph.radius };
        s_cull_cache.store_hashed(epoch, cam, model, mat, rhash, px, py, pz, cr, cs);
        if (cr != PSP_CULL_OUTSIDE)
        {
            s_fast_cull_model = model;
            s_fast_cull_mat = mat;
            if (mat) s_fast_cull_mat_copy = *mat;
            s_fast_cull_epoch = epoch;
            s_fast_cull_pre_cls = (cr == PSP_CULL_INSIDE) ? 1 : 0;
        }
    }
    return (fr == rwSPHEREOUTSIDE) ? 1 : 0;
}

S32 iModelSphereCull(xSphere* sphere)
{
    RwCamera* cam = RwCameraGetCurrentCamera();
    if (!cam || !sphere || sphere->r <= 0.0f) return 0;
    RwSphere sph;
    sph.center.x = sphere->center.x;
    sph.center.y = sphere->center.y;
    sph.center.z = sphere->center.z;
    sph.radius = sphere->r;
    return (RwCameraFrustumTestSphere(cam, &sph) == rwSPHEREOUTSIDE) ? 1 : 0;
}

extern "C" int psp_imodel_sphere_cull_cls(const void* sphere_xyzr)
{
    RwCamera* cam = RwCameraGetCurrentCamera();
    const xSphere* sphere = (const xSphere*)sphere_xyzr;
    if (!cam || !sphere || sphere->r <= 0.0f) return 0;
    RwSphere sph;
    sph.center.x = sphere->center.x;
    sph.center.y = sphere->center.y;
    sph.center.z = sphere->center.z;
    sph.radius = sphere->r;
    const RwFrustumTestResult fr = RwCameraFrustumTestSphere(cam, &sph);
    if (fr == rwSPHEREOUTSIDE) return -1;
    return (fr == rwSPHEREINSIDE) ? 1 : 0;
}

extern "C" void psp_imodel_seed_cull(const RpAtomic* model, const RwMatrixTag* mat,
                                     float cx, float cy, float cz, float r, int pre_cls)
{
    if (!model || pre_cls < 0 || r <= 0.0f)
    {
        s_seeded_model = NULL;
        return;
    }
    const uint32_t epoch = psp_gu_get_cull_epoch();
    if (epoch == 0u)
    {
        s_seeded_model = NULL;
        return;
    }
    s_seeded_model = model;
    s_seeded_mat = mat;
    s_seeded_epoch = epoch;
    s_seeded_cls = pre_cls ? 1 : 0;
    s_seeded_sph.center.x = cx;
    s_seeded_sph.center.y = cy;
    s_seeded_sph.center.z = cz;
    s_seeded_sph.radius = r;
}

S32 iModelCullPlusShadow(RpAtomic* model, RwMatrix* mat, xVec3* shadowVec, S32* shadowOutside)
{
    S32 out = iModelCull(model, mat);
    if (shadowOutside) *shadowOutside = 0;
    if (!out || !model || !shadowVec) return out;
    RwCamera* cam = RwCameraGetCurrentCamera();
    if (!cam) return out;
    // Test the swept volume, not just the caster sphere. Deliberately use the
    // six camera planes: a caster-only occluder/room reject says nothing about
    // its projected shadow. iModelCull already calculated worldBoundingSphere.
    const RwSphere& sphere = model->worldBoundingSphere;
    for (int i = 0; i < 6; ++i)
    {
        const RwPlane& p = cam->frustumPlanes[i].plane;
        float a = p.normal.x * sphere.center.x + p.normal.y * sphere.center.y +
                  p.normal.z * sphere.center.z - p.distance;
        float b = p.normal.x * shadowVec->x + p.normal.y * shadowVec->y +
                  p.normal.z * shadowVec->z - p.distance;
        if (a > sphere.radius && b > sphere.radius)
        {
            if (shadowOutside) *shadowOutside = 1;
            break;
        }
    }
    return out;
}

void iModelSetMaterialTexture(RpAtomic* model, void* texture)
{
    if (!model || !model->geometry) return;
    ((PspGeometryWrap*)model->geometry)->all_mats_alpha_255 = 0;
    if (model != s_last_material) s_mat_flags = 0;
    s_mat_idx = 0;
    RpGeometryForAllMaterials(model->geometry, set_mat_texture_cb, texture);
    s_mat_flags |= 0x4U;
    s_last_material = model;
}

void iModelSetMaterialAlpha(RpAtomic* model, U8 alpha)
{
    psp_gu_clear_instance_alpha_mod();
    if (!model || !model->geometry) return;
    if (model != s_last_material) s_mat_flags = 0;
    PspGeometryWrap* gw = (PspGeometryWrap*)model->geometry;
    if (alpha == 255u && (model->geometry->flags & rpGEOMETRYMODULATEMATERIALCOLOR) &&
        gw->all_mats_alpha_255 == 1u)
    {
        s_last_material = model;
        return;
    }
    model->geometry->flags |= rpGEOMETRYMODULATEMATERIALCOLOR;
    const RpMaterialList& ml = model->geometry->matList;
    if (ml.materials && ml.numMaterials > 0)
    {
        bool any_diff = false;
        for (RwInt32 i = 0; i < ml.numMaterials; ++i)
        {
            const RpMaterial* m = ml.materials[i];
            if (m && m->color.alpha != alpha)
            {
                any_diff = true;
                break;
            }
        }
        if (!any_diff)
        {
            if (alpha == 255u) gw->all_mats_alpha_255 = 1u;
            s_last_material = model;
            return;
        }
    }
    gw->all_mats_alpha_255 = 0u;
    s_mat_idx = 0;
    RpGeometryForAllMaterials(model->geometry, set_mat_alpha_cb, &alpha);
    s_mat_flags |= 0x1U;
    s_last_material = model;
}

void iModelMaterialMul(RpAtomic* model, F32 rm, F32 gm, F32 bm)
{
    psp_gu_clear_instance_rgb_mod();
    if (!model || !model->geometry) return;
    if (model != s_last_material) s_mat_flags = 0;
    ((PspGeometryWrap*)model->geometry)->all_mats_alpha_255 = 0u;
    model->geometry->flags |= rpGEOMETRYMODULATEMATERIALCOLOR;
    MatMulParams p = { rm, gm, bm };
    s_mat_idx = 0;
    RpGeometryForAllMaterials(model->geometry, mul_mat_color_cb, &p);
    s_mat_flags |= 0x2U;
    s_last_material = model;
}

void iModelResetMaterial(RpAtomic* model)
{
    if (!model || !model->geometry) return;
    if (model != s_last_material) s_mat_flags = 0;
    if (s_mat_flags != 0)
    {
        ((PspGeometryWrap*)model->geometry)->all_mats_alpha_255 = 0u;
        s_mat_idx = 0;
        RpGeometryForAllMaterials(model->geometry, reset_mat_cb, NULL);
    }
    s_mat_flags = 0;
}

extern "C" void psp_imodel_expect_bucket_orig(const void* orig_atomic)
{
    s_bucket_orig_model = (const RpAtomic*)orig_atomic;
}

extern "C" int psp_imodel_mat_dirty(void)
{
    return s_mat_flags != 0 ? 1 : 0;
}

extern "C" int psp_imodel_has_tex_override(void)
{
    return (s_mat_flags & 0x4U) != 0 ? 1 : 0;
}

extern "C" int psp_imodel_last_cull_pre_cls(void)
{
    return s_fast_cull_pre_cls;
}

extern "C" int psp_imodel_try_skip_opaque_mat(RpAtomic* model)
{
    if (!model || !model->geometry) return 0;
    PspGeometryWrap* gw = (PspGeometryWrap*)model->geometry;
    if (gw->all_mats_alpha_255 == 0u)
    {
        const RpMaterialList& ml = model->geometry->matList;
        bool all_255 = true;
        if (ml.materials && ml.numMaterials > 0)
        {
            for (RwInt32 i = 0; i < ml.numMaterials; ++i)
            {
                const RpMaterial* m = ml.materials[i];
                if (m && m->color.alpha != 255u)
                {
                    all_255 = false;
                    break;
                }
            }
        }
        gw->all_mats_alpha_255 = all_255 ? 1u : 2u;
    }
    if (gw->all_mats_alpha_255 == 1u)
    {
        if (model != s_last_material) s_mat_flags = 0;
        s_last_material = model;
        return s_mat_flags == 0 ? 1 : 0;
    }
    return 0;
}

U32 iModelVertCount(RpAtomic* model)
{
    return (model && model->geometry) ? (U32)model->geometry->numVertices : 0;
}

U32 iModelVertEval(RpAtomic* model, U32 index, U32 count, RwMatrixTag* mat, xVec3* vert, xVec3* dest)
{
    if (!model || !model->geometry || !model->geometry->morphTarget || !dest) return 0;
    RpGeometry* geom = model->geometry;
    U32 total = (U32)geom->numVertices;
    const xVec3* src = vert;
    if (!src)
    {
        if (index >= total || count == 0) return 0;
        if (count > total - index) count = total - index;
        src = (const xVec3*)geom->morphTarget[0].verts;
        if (!src) return 0;
        src += index;
    }

    RpSkin* skin = RpSkinGeometryGetSkin(geom);
    if (skin && mat && skin->skinToBoneMatrices && skin->vertexBoneWeights && skin->vertexBoneIndices &&
        index + count <= skin->numVertices)
    {
        skin_xform(dest, src, mat, skin->skinToBoneMatrices,
                   (const F32*)(skin->vertexBoneWeights + index),
                   skin->vertexBoneIndices + index, count, skin->numBones);
    }
    else if (mat)
    {
        RwV3dTransformPoints((RwV3d*)dest, (const RwV3d*)src, (RwInt32)count, mat);
    }
    else
    {
        memcpy(dest, src, count * sizeof(xVec3));
    }
    return count;
}

U32 iModelNormalEval(xVec3* out, const RpAtomic& m, const RwMatrixTag* mat, size_t index, S32 size, const xVec3* in)
{
    if (!out || !m.geometry || !m.geometry->morphTarget) return 0;
    RpGeometry* geom = m.geometry;
    U32 total = (U32)geom->numVertices;
    const xVec3* src = in;
    if (!src)
    {
        if (index >= total) return 0;
        S32 max_size = (S32)(total - (U32)index);
        if (size < 0 || size > max_size) size = max_size;
        src = (const xVec3*)geom->morphTarget[0].normals;
    }
    if (size <= 0) return 0;
    U32 count = (U32)size;
    if (!src)
    {
        for (U32 i = 0; i < count; ++i)
        {
            out[i].x = 0.0f;
            out[i].y = 1.0f;
            out[i].z = 0.0f;
        }
        return count;
    }
    src += index;

    RpSkin* skin = RpSkinGeometryGetSkin(geom);
    if (skin && mat && skin->skinToBoneMatrices && skin->vertexBoneWeights && skin->vertexBoneIndices &&
        index + count <= skin->numVertices)
    {
        skin_normals(out, src, mat, skin->skinToBoneMatrices,
                     (const F32*)(skin->vertexBoneWeights + index),
                     skin->vertexBoneIndices + index, count, skin->numBones);
    }
    else if (mat)
    {
        xMat3x3 nmat;
        xMat3x3Normalize(&nmat, (const xMat3x3*)mat);
        for (U32 i = 0; i < count; ++i)
        {
            xVec3 n = src[i];
            out[i].x = n.x * nmat.right.x + n.y * nmat.up.x + n.z * nmat.at.x;
            out[i].y = n.x * nmat.right.y + n.y * nmat.up.y + n.z * nmat.at.y;
            out[i].z = n.x * nmat.right.z + n.y * nmat.up.z + n.z * nmat.at.z;
        }
    }
    else
    {
        memcpy(out, src, count * sizeof(xVec3));
    }
    return count;
}

void iModelTagEval(RpAtomic* model, const xModelTag* tag, RwMatrixTag* mat, xVec3* dest)
{
    if (!dest) return;
    if (!tag)
    {
        dest->x = 0.0f; dest->y = 0.0f; dest->z = 0.0f;
        return;
    }
    if (mat && tag->wt[0] != 0.0f && model && model->geometry)
    {
        RpSkin* skin = RpSkinGeometryGetSkin(model->geometry);
        if (skin && skin->skinToBoneMatrices && skin->numBones > 0)
        {
            skin_xform(dest, &tag->v, mat, skin->skinToBoneMatrices,
                       tag->wt, &tag->matidx, 1, skin->numBones);
            return;
        }
    }
    if (mat)
    {
        RwV3dTransformPoints((RwV3d*)dest, (const RwV3d*)&tag->v, 1, mat);
    }
    else
    {
        *dest = tag->v;
    }
}

void iModelTagEval(RpAtomic* model, const xModelTagWithNormal* tag, RwMatrixTag* mat, xVec3* dest, xVec3* normal)
{
    if (dest)
    {
        if (!tag) { dest->x = 0.0f; dest->y = 0.0f; dest->z = 0.0f; }
        else iModelTagEval(model, (const xModelTag*)tag, mat, dest);
    }
    if (normal)
    {
        if (!tag)
        {
            normal->x = 0.0f; normal->y = 1.0f; normal->z = 0.0f;
        }
        else if (mat && tag->wt[0] != 0.0f && model && model->geometry)
        {
            RpSkin* skin = RpSkinGeometryGetSkin(model->geometry);
            if (skin && skin->skinToBoneMatrices && skin->numBones > 0)
            {
                skin_normals(normal, &tag->normal, mat, skin->skinToBoneMatrices,
                             tag->wt, &tag->matidx, 1, skin->numBones);
                return;
            }
            xVec3 n = tag->normal;
            normal->x = n.x * mat->right.x + n.y * mat->up.x + n.z * mat->at.x;
            normal->y = n.x * mat->right.y + n.y * mat->up.y + n.z * mat->at.y;
            normal->z = n.x * mat->right.z + n.y * mat->up.z + n.z * mat->at.z;
        }
        else if (mat)
        {
            xVec3 n = tag->normal;
            normal->x = n.x * mat->right.x + n.y * mat->up.x + n.z * mat->at.x;
            normal->y = n.x * mat->right.y + n.y * mat->up.y + n.z * mat->at.y;
            normal->z = n.x * mat->right.z + n.y * mat->up.z + n.z * mat->at.z;
        }
        else
        {
            *normal = tag->normal;
        }
    }
}

U32 iModelTagSetup(xModelTag* tag, RpAtomic* model, F32 x, F32 y, F32 z)
{
    return model_tag_internal(tag, model, x, y, z, -1);
}

U32 iModelTagSetup(xModelTagWithNormal* tag, RpAtomic* model, F32 x, F32 y, F32 z)
{
    U32 index = model_tag_internal(tag, model, x, y, z, -1);
    if (tag)
    {
        if (model && model->geometry && model->geometry->morphTarget &&
            model->geometry->morphTarget[0].normals && index < (U32)model->geometry->numVertices)
        {
            const xVec3* normals = (const xVec3*)model->geometry->morphTarget[0].normals;
            tag->normal = normals[index];
        }
        else
        {
            tag->normal.x = 0.0f;
            tag->normal.y = 1.0f;
            tag->normal.z = 0.0f;
        }
    }
    return index;
}

static inline void quat_to_rwmat_fast(const xQuat& q, const xVec3& a, RwMatrixTag& t)
{
    const F32 qx = q.v.x;
    const F32 qy = q.v.y;
    const F32 qz = q.v.z;
    const F32 qs = -q.s;
    const F32 tx = 2.0f * qx;
    const F32 ty = 2.0f * qy;
    const F32 tz = 2.0f * qz;
    const F32 tsx = tx * qs;
    const F32 tsy = ty * qs;
    const F32 tsz = tz * qs;
    const F32 txx = tx * qx;
    const F32 txy = ty * qx;
    const F32 txz = tz * qx;
    const F32 tyy = ty * qy;
    const F32 tyz = tz * qy;
    const F32 tzz = tz * qz;

    t.right.x = (1.0f - tyy) - tzz;
    t.right.y = txy - tsz;
    t.right.z = txz + tsy;
    t.flags = 0;

    t.up.x = txy + tsz;
    t.up.y = (1.0f - tzz) - txx;
    t.up.z = tyz - tsx;
    t.pad1 = 0;

    t.at.x = txz - tsy;
    t.at.y = tyz + tsx;
    t.at.z = (1.0f - txx) - tyy;
    t.pad2 = 0;

    t.pos.x = a.x;
    t.pos.y = a.y;
    t.pos.z = a.z;
    t.pad3 = 0;
}

void iModelAnimMatrices(RpAtomic* model, xQuat* quat, xVec3* tran, RwMatrixTag* mat)
{
    if (!model || !quat || !tran || !mat) return;
    RpHAnimHierarchy* h = get_atomic_hierarchy(model);
    if (!h || h->numNodes <= 0 || !h->pNodeInfo) return;

    // Pointer stack avoids copying 64-byte RwMatrixTag on every push/pop/bone step.
    const RwMatrixTag* stack[34];
    int sp = 1;
    stack[0] = NULL; // NULL denotes identity matrix
    stack[1] = NULL;
    const RwMatrixTag* cur = NULL;

    const S32 numNodes = h->numNodes;
    const RpHAnimNodeInfo* nodes = h->pNodeInfo;
    for (S32 i = 0; i < numNodes; ++i)
    {
        const U32 flags = (U32)nodes[i].flags;
        if ((flags & 2U) && sp < 32)
        {
            stack[++sp] = cur;
        }

        if (cur == NULL)
        {
            quat_to_rwmat_fast(quat[i], tran[i], mat[i]);
        }
        else
        {
            RwMatrixTag local __attribute__((aligned(16)));
            quat_to_rwmat_fast(quat[i], tran[i], local);
#if BFBB_HAS_PSP_VFPU
            if (__builtin_expect(
                    g_psp_vfpu_enabled && sizeof(RwMatrixTag) == 64u &&
                    psp_is_aligned16(cur) && psp_is_aligned16(&mat[i]), 1))
            {
                // Row-vector local * cur == column-major cur * local.
                psp_vfpu_mul_rw_rw_to_psp_raw(cur, &local, &mat[i]);
                mat[i].flags = 0;
            }
            else
#endif
            {
                psp_rwmat_mul_affine_scalar((float*)&mat[i], (const float*)&local, (const float*)cur);
            }
            mat[i].pad1 = 0;
            mat[i].pad2 = 0;
            mat[i].pad3 = 0;
        }

        if (flags & 1U)
        {
            cur = (sp > 1) ? stack[sp--] : NULL;
        }
        else
        {
            cur = &mat[i];
        }
    }
}

static void imodel_render_impl(RpAtomic* model, RwMatrix* mat, int forced_pre_cls)
{
    if (!model || !mat) return;

    RpHAnimHierarchy* hierarchy = NULL;
    RwMatrixTag* old_mats = NULL;
    if (model->geometry && RpSkinGeometryGetSkin(model->geometry))
    {
        hierarchy = get_atomic_hierarchy(model);
        if (hierarchy)
        {
            old_mats = hierarchy->pMatrixArray;
            hierarchy->pMatrixArray = mat + 1;
        }
    }

    bool disabled_prelight = false;
    if (iModelHack_DisablePrelight != 0 && model->geometry)
    {
        if (model->geometry->flags & rpGEOMETRYPRELIT)
        {
            model->geometry->flags &= ~rpGEOMETRYPRELIT;
            disabled_prelight = true;
        }
    }

    if (!model->renderCallBack || model->renderCallBack == AtomicDefaultRenderCallBack)
    {
        int pre_cls = forced_pre_cls;
        if (pre_cls == -2)
        {
            pre_cls = -1;
        }
        else if (pre_cls < 0)
        {
            if (s_fast_cull_model == model && s_fast_cull_mat == mat && s_fast_cull_pre_cls >= 0 &&
                fast_cull_mat_equal(mat, s_fast_cull_mat_copy))
            {
                const uint32_t epoch = psp_gu_get_cull_epoch();
                if (epoch != 0u && epoch == s_fast_cull_epoch)
                {
                    pre_cls = s_fast_cull_pre_cls;
                }
                s_fast_cull_model = NULL;
            }
            if (pre_cls < 0)
            {
                RwCamera* cam = RwCameraGetCurrentCamera();
                const uint32_t epoch = cam ? psp_gu_get_cull_epoch() : 0u;
                PspCullCacheSphere cached_sph;
                pre_cls = s_cull_cache.lookup_pre_cls(
                    epoch, cam, model, mat,
                    mat->right.x, mat->up.y, mat->at.z,
                    mat->pos.x, mat->pos.y, mat->pos.z,
                    &cached_sph,
                    mat->right.y, mat->right.z, mat->up.x, mat->up.z, mat->at.x, mat->at.y);
                if (pre_cls >= 0)
                {
                    model->worldBoundingSphere.center.x = cached_sph.cx;
                    model->worldBoundingSphere.center.y = cached_sph.cy;
                    model->worldBoundingSphere.center.z = cached_sph.cz;
                    model->worldBoundingSphere.radius = cached_sph.r;
                }
            }
        }
        psp_gu_render_atomic_ex(model, mat, pre_cls);
    }
    else
    {
        RwFrame* frame = (RwFrame*)model->object.object.parent;
        RwMatrix saved_ltm;
        bool has_frame = (frame != NULL);
        if (has_frame)
        {
            saved_ltm = frame->ltm;
            frame->ltm = *mat;
        }
        model->renderCallBack(model);
        if (has_frame)
        {
            frame->ltm = saved_ltm;
        }
    }

    if (disabled_prelight && model->geometry && model->geometry->preLitLum != NULL)
    {
        model->geometry->flags |= rpGEOMETRYPRELIT;
    }

    if (hierarchy)
    {
        hierarchy->pMatrixArray = old_mats;
    }
}

void iModelRender(RpAtomic* model, RwMatrix* mat)
{
    imodel_render_impl(model, mat, -1);
}

extern "C" void psp_imodel_render_2d(RpAtomic* model, RwMatrixTag* mat, int pre_cls)
{
    imodel_render_impl(model, (RwMatrix*)mat, pre_cls);
}

extern "C" void psp_imodel_render_pre_cls(RpAtomic* model, RwMatrixTag* mat, int pre_cls)
{
    imodel_render_impl(model, (RwMatrix*)mat, pre_cls);
}

#if defined(PSP)
extern "C" __attribute__((section(".text.hot_skin"))) void psp_imodel_render_bucket(RpAtomic* model, const RpAtomic* orig_model, RwMatrixTag* mat)
#else
extern "C" void psp_imodel_render_bucket(RpAtomic* model, const RpAtomic* orig_model, RwMatrixTag* mat)
#endif
{
    if (!model || !mat) return;
    RwCamera* cam = RwCameraGetCurrentCamera();
    const uint32_t epoch = cam ? psp_gu_get_cull_epoch() : 0u;
    if (cam && epoch != 0u)
    {
        int cached_fr = 0;
        PspCullCacheSphere cached_sph;
        const float px = mat->pos.x;
        const float py = mat->pos.y;
        const float pz = mat->pos.z;
        const uint32_t rhash = PspModelCullCache::hash_rot3x3(
            mat->right.x, mat->up.y, mat->at.z,
            mat->right.y, mat->right.z, mat->up.x,
            mat->up.z, mat->at.x, mat->at.y);
        const RpAtomic* first_key = (orig_model && orig_model != model) ? orig_model : model;
        const RpAtomic* second_key = (orig_model && orig_model != model) ? model : NULL;
        if (s_cull_cache.lookup_hashed(epoch, cam, first_key, mat, rhash, px, py, pz, cached_fr, cached_sph) ||
            (second_key && s_cull_cache.lookup_hashed(epoch, cam, second_key, mat, rhash, px, py, pz, cached_fr, cached_sph)))
        {
            if (cached_fr == PSP_CULL_OUTSIDE) return;
            model->worldBoundingSphere.center.x = cached_sph.cx;
            model->worldBoundingSphere.center.y = cached_sph.cy;
            model->worldBoundingSphere.center.z = cached_sph.cz;
            model->worldBoundingSphere.radius = cached_sph.r;
            imodel_render_impl(model, (RwMatrix*)mat, (cached_fr == PSP_CULL_INSIDE) ? 1 : 0);
            return;
        }
    }
    // Cache miss in dense scenes (>256 visible models): render directly without
    // polluting s_cull_cache (avoiding eviction cascade across remaining bucket entries);
    // psp_gu_render_atomic_ex still performs exact frustum/guard-band classification.
    imodel_render_impl(model, (RwMatrix*)mat, -2);
}

struct iAnimSKBHeader;
void iAnimEvalSKB(iAnimSKBHeader* data, F32 time, U32 flags, xVec3* tran, xQuat* quat);

extern "C" void psp_eval_skb_hier(RpAtomic* atomic, const void* anim, float t_phase,
                                  U32 num_bones, U32 eval_flags, RwMatrixTag* out_hier)
{
    if (!atomic || !anim || !out_hier || num_bones == 0u || num_bones > 8u) return;
    xQuat q[8];
    xVec3 tr[8];
    memset(q, 0, sizeof(q));
    memset(tr, 0, sizeof(tr));
    if (eval_flags & 2u)
    {
        if (num_bones > 1u)
            iAnimEvalSKB((iAnimSKBHeader*)anim, t_phase, 2u, tr + 1, q + 1);
    }
    else
    {
        iAnimEvalSKB((iAnimSKBHeader*)anim, t_phase, 0u, tr, q);
    }
    iModelAnimMatrices(atomic, q, tr, out_hier);
}

extern "C" void psp_model_on_scene_change(void)
{
    s_cull_cache.reset(0u);
    s_fast_cull_model = NULL;
    s_fast_cull_mat = NULL;
    s_fast_cull_epoch = 0u;
    s_fast_cull_pre_cls = -1;
    s_seeded_model = NULL;
    s_seeded_mat = NULL;
    s_seeded_epoch = 0u;
    s_seeded_cls = -1;
    s_bucket_orig_model = NULL;
    s_last_material = NULL;
    s_mat_idx = 0u;
    s_mat_flags = 0u;
    s_last_atomic_count = 0u;
    memset(s_last_atomic_list, 0, sizeof(s_last_atomic_list));
}
