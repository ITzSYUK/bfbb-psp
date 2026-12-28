#include "iEnv.h"
#include "iModel.h"
#include "psp_shadow.h"
#include "rw_psp_internal.h"
#include "psp_env_pvs.h"
#include "psp_simp_batch.h"
#include "psp_cam_rel.h"
#include "xClumpColl.h"
#include "xMemMgr.h"

extern "C" {
#include "platform.h"
}

#include <pspkernel.h>
#include <math.h>
#include <string.h>

namespace
{
struct PspEnvRenderItem
{
    RpAtomic* atomic;
    const RwMatrix* ltm;
    RwSphere worldSphere;
    uintptr_t mat_key;
    uint8_t nflags_state; // nodeFlags & 0x6 (0x4=cull_off, 0x2=zwrite_off)
    uint8_t is_identity;
    uint8_t is_default_cb;
    U16 group;
    U16 node_idx;
};

struct PspEnvRenderGroup
{
    RwSphere bound;
    RwFrustumTestResult visibility;
    U32 count;
};

struct PspEnvRenderPlan
{
    const iEnv* owner;
    const xJSPHeader* jsp;
    PspEnvRenderItem* items;
    PspEnvRenderGroup* groups;
    const void* pvs;         // borrowed PspEnvPvsHeader* from PspClumpWrap
    const void* simp_header; // borrowed PspSimpBatchHeader* from PspClumpWrap
    void* simp_rt;           // owned PspSimpBatchRuntime[simp_count]
    U32 simp_count;
    U32 group_count;
    U32 count;
    U32 skipped_hidden;
    U32 skipped_merged;
    U32 anchored_jsps;
    float world_anchor[3];
    uint8_t world_anchor_init;
    U32 anchor_rebases;
    U32 anchor_max_us;
};

static PspEnvRenderPlan s_env_plans[2] = {};
static const PspSimpBatchHeader* s_active_simp_batch = NULL;
static bool s_group_cull_enabled;
enum { JSP_GROUP_SIZE = 8 };
static const U16 NO_GROUP = 0xFFFF;

struct PspSimpBatchRuntime
{
    PspGeometryWrap gw;
    RpMaterial mat;
    RpMaterial* mat_ptr;
    RwTexture* base_tex;
    RwTexture tex_local;
    RwSphere worldSphere;
    float max_dist_sq;
    uint32_t flags;
};

static bool env_mat_is_identity(const RwMatrix* ltm)
{
    if (!ltm) return true;
    return ltm->pos.x == 0.0f && ltm->pos.y == 0.0f && ltm->pos.z == 0.0f &&
           ltm->right.x == 1.0f && ltm->right.y == 0.0f && ltm->right.z == 0.0f &&
           ltm->up.x == 0.0f && ltm->up.y == 1.0f && ltm->up.z == 0.0f &&
           ltm->at.x == 0.0f && ltm->at.y == 0.0f && ltm->at.z == 1.0f;
}

static __attribute__((noinline, optimize("Os")))
void transform_env_sphere(RwSphere& sphere, const RwMatrix& ltm)
{
    const RwV3d c = sphere.center;
    sphere.center.x = c.x * ltm.right.x + c.y * ltm.up.x + c.z * ltm.at.x + ltm.pos.x;
    sphere.center.y = c.x * ltm.right.y + c.y * ltm.up.y + c.z * ltm.at.y + ltm.pos.y;
    sphere.center.z = c.x * ltm.right.z + c.y * ltm.up.z + c.z * ltm.at.z + ltm.pos.z;
    const F32 sx = ltm.right.x * ltm.right.x + ltm.right.y * ltm.right.y + ltm.right.z * ltm.right.z;
    const F32 sy = ltm.up.x * ltm.up.x + ltm.up.y * ltm.up.y + ltm.up.z * ltm.up.z;
    const F32 sz = ltm.at.x * ltm.at.x + ltm.at.y * ltm.at.y + ltm.at.z * ltm.at.z;
    const F32 smax = sx > sy ? (sx > sz ? sx : sz) : (sy > sz ? sy : sz);
    if (smax > 0.0f && fabsf(smax - 1.0f) > 1e-3f) sphere.radius *= sqrtf(smax);
}

static void release_chunk_table_local(PspMeshChunkTable* tbl)
{
    if (!tbl) return;
    if (tbl->mesh_chunk_offset) RwFree(tbl->mesh_chunk_offset);
    if (tbl->mesh_chunk_count) RwFree(tbl->mesh_chunk_count);
    if (tbl->mesh_super_offset) RwFree(tbl->mesh_super_offset);
    if (tbl->mesh_super_count) RwFree(tbl->mesh_super_count);
    if (tbl->chunks) RwFree(tbl->chunks);
    if (tbl->supers) RwFree(tbl->supers);
    if (tbl->meshes) RwFree(tbl->meshes);
    RwFree(tbl);
}

static void clear_env_plan(PspEnvRenderPlan& plan)
{
    if (plan.simp_header && plan.simp_header == (const void*)s_active_simp_batch)
        s_active_simp_batch = NULL;
    if (plan.simp_rt)
    {
        PspSimpBatchRuntime* rts = (PspSimpBatchRuntime*)plan.simp_rt;
        for (U32 i = 0; i < plan.simp_count; ++i)
        {
            if (rts[i].base_tex)
            {
                RwTextureDestroy(rts[i].base_tex);
                rts[i].base_tex = NULL;
            }
            if (rts[i].gw.psp_gu_chunks)
            {
                release_chunk_table_local(rts[i].gw.psp_gu_chunks);
                rts[i].gw.psp_gu_chunks = NULL;
            }
        }
        RwFree(plan.simp_rt);
    }
    if (plan.anchor_rebases > 0u)
    {
        platform_log("EnvAnchor: rebases=%u max_us=%u final=(%.0f,%.0f,%.0f)",
                     (unsigned)plan.anchor_rebases, (unsigned)plan.anchor_max_us,
                     (double)plan.world_anchor[0], (double)plan.world_anchor[1], (double)plan.world_anchor[2]);
    }
    if (plan.groups) RwFree(plan.groups);
    if (plan.items) RwFree(plan.items);
    memset(&plan, 0, sizeof(plan));
}

static bool is_jsp_anchorable(const PspGeometryWrap* gw)
{
    if (!gw || gw->skin || gw->geom.refCount > 1)
        return false;
    const PspGuGeomData* gu = gw->psp_gu_data;
    if (!gu || gw->psp_gu_size < sizeof(PspGuGeomData) ||
        gu->magic != 0x31505350u || gu->version != 5u ||
        gu->vertex_stride != sizeof(PspGuVertex24) || gu->mesh_count == 0u)
        return false;
    const uint32_t table_end = (uint32_t)sizeof(PspGuGeomData) +
                               gu->mesh_count * (uint32_t)sizeof(PspGuMeshEntry);
    if (table_end > gw->psp_gu_size) return false;
    const uint8_t* base = (const uint8_t*)gu;
    const PspGuMeshEntry* entries = (const PspGuMeshEntry*)(base + sizeof(PspGuGeomData));
    for (uint32_t mi = 0; mi < gu->mesh_count; ++mi)
    {
        const PspGuMeshEntry& e = entries[mi];
        const uint32_t stored = psp_gu_stored_vertices(e);
        if (stored == 0u) continue;
        if (e.vertex_offset < table_end || e.vertex_offset > gw->psp_gu_size ||
            stored > (gw->psp_gu_size - e.vertex_offset) / sizeof(PspGuVertex24))
            return false;
    }
    return true;
}

static void release_env_plan(const iEnv* env)
{
    if (!env) return;
    for (int i = 0; i < 2; ++i)
    {
        if (s_env_plans[i].owner == env)
        {
            clear_env_plan(s_env_plans[i]);
        }
    }
}

static PspEnvRenderPlan* find_env_plan(const iEnv* env, const xJSPHeader* jsp)
{
    for (int i = 0; i < 2; ++i)
    {
        if (s_env_plans[i].owner == env && s_env_plans[i].jsp == jsp && s_env_plans[i].items)
            return &s_env_plans[i];
    }
    return NULL;
}

#pragma GCC push_options
#pragma GCC optimize ("Os")

struct CompareGroupCenters
{
    const PspEnvRenderItem* items;
    int axis;

    float coordinate(U16 i) const
    {
        const RwV3d& c = items[i].worldSphere.center;
        return axis == 0 ? c.x : axis == 1 ? c.y : c.z;
    }

    bool operator()(U16 a, U16 b) const
    {
        const float x = coordinate(a), y = coordinate(b);
        return x < y || (x == y && a < b);
    }
};

static void partition_env_order(U16* order, U32 count, U32 split, const CompareGroupCenters& cmp)
{
    U32 first = 0, last = count - 1;
    while (first < last)
    {
        const U32 middle = first + (last - first) / 2;
        const U16 pivot = order[middle];
        order[middle] = order[last];
        U32 boundary = first;
        for (U32 i = first; i < last; ++i)
        {
            if (!cmp(order[i], pivot)) continue;
            const U16 item = order[i];
            order[i] = order[boundary];
            order[boundary++] = item;
        }
        order[last] = order[boundary];
        order[boundary] = pivot;
        if (boundary == split) return;
        if (boundary < split) first = boundary + 1;
        else last = boundary - 1;
    }
}

static void add_env_groups(PspEnvRenderPlan& plan, U16* order, U32 count)
{
    RwV3d inf = plan.items[order[0]].worldSphere.center;
    RwV3d sup = inf;
    for (U32 i = 1; i < count; ++i)
    {
        const RwV3d& c = plan.items[order[i]].worldSphere.center;
        inf.x = fminf(inf.x, c.x); sup.x = fmaxf(sup.x, c.x);
        inf.y = fminf(inf.y, c.y); sup.y = fmaxf(sup.y, c.y);
        inf.z = fminf(inf.z, c.z); sup.z = fmaxf(sup.z, c.z);
    }
    if (count > JSP_GROUP_SIZE)
    {
        const float dx = sup.x - inf.x, dy = sup.y - inf.y, dz = sup.z - inf.z;
        CompareGroupCenters by_axis = { plan.items, dx >= dy && dx >= dz ? 0 : dy >= dz ? 1 : 2 };
        const U32 split = ((count + JSP_GROUP_SIZE) / (2 * JSP_GROUP_SIZE)) * JSP_GROUP_SIZE;
        partition_env_order(order, count, split, by_axis);
        add_env_groups(plan, order, split);
        add_env_groups(plan, order + split, count - split);
        return;
    }

    // The groups are a lookup beside the ordered render plan. Only the
    // indices are partitioned, so transparent surfaces keep their draw order.
    RwSphere bound = {};
    bound.center.x = (inf.x + sup.x) * 0.5f;
    bound.center.y = (inf.y + sup.y) * 0.5f;
    bound.center.z = (inf.z + sup.z) * 0.5f;
    for (U32 i = 0; i < count; ++i)
    {
        const RwSphere& s = plan.items[order[i]].worldSphere;
        const float dx = s.center.x - bound.center.x;
        const float dy = s.center.y - bound.center.y;
        const float dz = s.center.z - bound.center.z;
        bound.radius = fmaxf(bound.radius, sqrtf(dx * dx + dy * dy + dz * dz) + s.radius);
    }
    bound.radius = bound.radius * 1.001f + 0.02f;
    if (!isfinite(bound.radius)) return;
    for (U32 i = 0; i < count; ++i)
        plan.items[order[i]].group = (U16)plan.group_count;
    PspEnvRenderGroup& group = plan.groups[plan.group_count++];
    group.bound = bound;
    group.count = count;
}

static void build_env_groups(PspEnvRenderPlan& plan)
{
    if (!s_group_cull_enabled || plan.count < JSP_GROUP_SIZE || plan.count >= NO_GROUP) return;
    U16* order = (U16*)RwMalloc(plan.count * sizeof(U16));
    if (!order) return;
    U32 count = 0;
    for (U32 i = 0; i < plan.count; ++i)
    {
        const PspEnvRenderItem& it = plan.items[i];
        const RwSphere& s = it.worldSphere;
        if (it.is_identity && it.is_default_cb && s.radius > 0.0f && isfinite(s.radius) &&
            isfinite(s.center.x) && isfinite(s.center.y) && isfinite(s.center.z))
            order[count++] = (U16)i;
    }
    if (count >= JSP_GROUP_SIZE)
    {
        plan.groups = (PspEnvRenderGroup*)RwCalloc((count + JSP_GROUP_SIZE - 1) / JSP_GROUP_SIZE,
                                                  sizeof(PspEnvRenderGroup));
        if (plan.groups) add_env_groups(plan, order, count);
    }
    RwFree(order);
}

static void build_env_plan(const iEnv* env)
{
    if (!env || !env->jsp || !env->jsp->clump) return;
    release_env_plan(env);

    PspEnvRenderPlan* slot = NULL;
    for (int i = 0; i < 2; ++i)
    {
        if (!s_env_plans[i].owner) { slot = &s_env_plans[i]; break; }
    }
    if (!slot)
    {
        clear_env_plan(s_env_plans[0]);
        slot = &s_env_plans[0];
    }

    RpClump* clump = env->jsp->clump;
    xJSPNodeInfo* nodeInfo = env->jsp->jspNodeList;
    U32 nodeCount = env->jsp->jspNodeCount;

    U32 total_vis = 0;
    U32 skipped_hidden = 0;
    U32 skipped_merged = 0;
    RwLLLink* cur = rwLinkListGetFirstLLLink(&clump->atomicList);
    RwLLLink* end = rwLinkListGetTerminator(&clump->atomicList);
    while (cur != end)
    {
        RpAtomic* apAtom = rwLLLinkGetData(cur, RpAtomic, inClumpLink);
        if (!apAtom)
        {
            ++skipped_hidden;
        }
        else
        {
            if (!(RpAtomicGetFlags(apAtom) & rpATOMICRENDER))
                ++skipped_hidden;
            const PspGeometryWrap* gw = (const PspGeometryWrap*)apAtom->geometry;
            const PspGuGeomData* gu = gw ? gw->psp_gu_data : NULL;
            if (gu && gu->magic == 0x31505350u && gu->version >= 3u && gu->mesh_count == 0u)
                ++skipped_merged;
            else
                ++total_vis;
        }
        cur = rwLLLinkGetNext(cur);
    }

    if (total_vis == 0) return;
    PspEnvRenderItem* items = (PspEnvRenderItem*)RwMalloc((size_t)total_vis * sizeof(PspEnvRenderItem));
    if (!items) return;

    U32 out_idx = 0;
    U32 nodeIdx = 0;
    U32 anchored_jsps = 0;
    cur = rwLinkListGetFirstLLLink(&clump->atomicList);
    while (cur != end && out_idx < total_vis)
    {
        RpAtomic* apAtom = rwLLLinkGetData(cur, RpAtomic, inClumpLink);
        S32 nflags = (nodeInfo && nodeIdx < nodeCount) ? nodeInfo[nodeIdx].nodeFlags : 0;
        if (apAtom)
        {
            PspGeometryWrap* gw = (PspGeometryWrap*)apAtom->geometry;
            const PspGuGeomData* gu = gw ? gw->psp_gu_data : NULL;
            if (!(gu && gu->magic == 0x31505350u && gu->version >= 3u && gu->mesh_count == 0u))
            {
                RwFrame* frame = RpAtomicGetFrame(apAtom);
                const RwMatrix* ltm = frame ? &frame->ltm : NULL;
                bool is_id = env_mat_is_identity(ltm);
                if (is_id && is_jsp_anchorable(gw))
                    ++anchored_jsps;
                RwSphere sph = apAtom->boundingSphere;
                if (gu && gu->magic == 0x31505350u && gu->version >= 3u && gu->mesh_count > 0u)
                {
                    const PspGuMeshEntry* e0 = (const PspGuMeshEntry*)(gu + 1);
                    float ms[4];
                    if (psp_gu_mesh_sphere(gu, *e0, ms))
                    {
                        sph.center.x = ms[0];
                        sph.center.y = ms[1];
                        sph.center.z = ms[2];
                        sph.radius = ms[3];
                        apAtom->boundingSphere = sph;
                    }
                }
                if (!is_id && ltm) transform_env_sphere(sph, *ltm);
                apAtom->worldBoundingSphere = sph;

                PspEnvRenderItem& it = items[out_idx++];
                it.atomic = apAtom;
                it.ltm = ltm;
                it.worldSphere = sph;
                it.mat_key = 0;
                if (apAtom->geometry && apAtom->geometry->matList.numMaterials > 0 &&
                    apAtom->geometry->matList.materials && apAtom->geometry->matList.materials[0])
                {
                    const RpMaterial* m0 = apAtom->geometry->matList.materials[0];
                    it.mat_key = (uintptr_t)(m0->texture ? (const void*)m0->texture : (const void*)m0);
                }
                it.nflags_state = (uint8_t)(nflags & 0x6);
                it.is_identity = is_id ? 1u : 0u;
                it.is_default_cb = (!apAtom->renderCallBack || apAtom->renderCallBack == AtomicDefaultRenderCallBack) ? 1u : 0u;
                it.group = NO_GROUP;
                it.node_idx = (U16)nodeIdx;
            }
        }
        cur = rwLLLinkGetNext(cur);
        ++nodeIdx;
    }

    // Preserve exact authored JSP draw order (0..N-1): many BFBB decals/shadows/sand-edges
    // (shadow, shadow_round_rb, rb02_lightpool, sand_gl_edge, ground_alpha2, long_shadows)
    // keep zwrite_on (nflags_state & 0x2 == 0) and rely on drawing AFTER floors/walls/piers.
    slot->owner = env;
    slot->jsp = env->jsp;
    slot->items = items;
    slot->count = out_idx;
    slot->skipped_hidden = skipped_hidden;
    slot->skipped_merged = skipped_merged;
    slot->anchored_jsps = anchored_jsps;

    const PspClumpWrap* cw = (const PspClumpWrap*)clump;
    if (cw && cw->psp_env_pvs)
    {
        const PspEnvPvsHeader* ph = (const PspEnvPvsHeader*)cw->psp_env_pvs;
        if (ph->node_count == nodeCount)
            slot->pvs = ph;
    }
    if (cw && cw->psp_simp_batch)
    {
        const PspSimpBatchHeader* sh = (const PspSimpBatchHeader*)cw->psp_simp_batch;
        const uint8_t* base = (const uint8_t*)sh;
        const PspSimpBatchEntry* entries = (const PspSimpBatchEntry*)(base + sh->entries_off);
        PspSimpBatchRuntime* rts = (PspSimpBatchRuntime*)RwCalloc(sh->batch_count, sizeof(PspSimpBatchRuntime));
        if (rts)
        {
            for (U32 bi = 0; bi < sh->batch_count; ++bi)
            {
                const PspSimpBatchEntry& e = entries[bi];
                PspSimpBatchRuntime& rt = rts[bi];
                rt.mat.color.red   = e.mat_rgba[0];
                rt.mat.color.green = e.mat_rgba[1];
                rt.mat.color.blue  = e.mat_rgba[2];
                rt.mat.color.alpha = e.mat_rgba[3];
                RwTexture* base_tex = (e.flags & PSP_SIMP_FLAG_HAS_TEXTURE) && e.tex_name[0]
                                          ? psp_rw_lookup_texture_by_name(e.tex_name)
                                          : NULL;
                if (base_tex)
                {
                    base_tex->refCount++;
                    rt.base_tex = base_tex;
                    rt.tex_local = *base_tex;
                    if (e.filter_addr)
                        rt.tex_local.filterAddressing = e.filter_addr;
                    rt.mat.texture = &rt.tex_local;
                }
                else
                {
                    rt.mat.texture = NULL;
                }
                rt.mat_ptr = &rt.mat;
                rt.gw.geom.matList.materials = &rt.mat_ptr;
                rt.gw.geom.matList.numMaterials = 1;
                rt.gw.psp_gu_data = (PspGuGeomData*)(base + e.psp1_off);
                rt.gw.psp_gu_size = e.psp1_size;
                rt.worldSphere.center.x = e.cx;
                rt.worldSphere.center.y = e.cy;
                rt.worldSphere.center.z = e.cz;
                rt.worldSphere.radius = e.r;
                rt.max_dist_sq = e.max_dist_sq;
                rt.flags = e.flags;
            }
            slot->simp_header = sh;
            slot->simp_rt = rts;
            slot->simp_count = sh->batch_count;
            s_active_simp_batch = sh;
        }
    }
    build_env_groups(*slot);
}

#pragma GCC pop_options

void set_bsp_slot(iEnv* env, S32 dataType, RpWorld* bsp)
{
    if (!env) return;
    if (dataType == 0) env->world = bsp;
    else if (dataType == 1) env->collision = bsp;
    else if (dataType == 2) env->fx = bsp;
    else if (dataType == 3) env->camera = bsp;
}
} // namespace

void psp_env_set_group_cull(bool enabled)
{
    s_group_cull_enabled = enabled;
}

extern "C" void psp_env_on_jsp_destroy(const void* jsp)
{
    if (!jsp) return;
    for (int i = 0; i < 2; ++i)
    {
        if (s_env_plans[i].jsp == (const xJSPHeader*)jsp)
        {
            clear_env_plan(s_env_plans[i]);
        }
    }
}

void psp_env_sync_world_anchor(float cam_x, float cam_y, float cam_z)
{
    bool waited_ge = false;
    for (int pi = 0; pi < 2; ++pi)
    {
        PspEnvRenderPlan& plan = s_env_plans[pi];
        if (!plan.items || plan.count == 0u || plan.anchored_jsps == 0u)
            continue;
        float new_ax = 0.0f, new_ay = 0.0f, new_az = 0.0f;
        const bool initialized = (plan.world_anchor_init != 0u);
        const bool need = psp_scene_anchor_needs_rebase(
            cam_x, cam_y, cam_z,
            plan.world_anchor[0], plan.world_anchor[1], plan.world_anchor[2],
            initialized, new_ax, new_ay, new_az);
        plan.world_anchor_init = 1u;
        if (!need) continue;

        if (!waited_ge)
        {
            psp_gu_wait_idle_for_rebase();
            waited_ge = true;
        }
        const uint64_t t0 = platform_time_us();
        const float old_ax = plan.world_anchor[0];
        const float old_ay = plan.world_anchor[1];
        const float old_az = plan.world_anchor[2];
        const float dx = new_ax - old_ax;
        const float dy = new_ay - old_ay;
        const float dz = new_az - old_az;
        const uint8_t new_has = (new_ax != 0.0f || new_ay != 0.0f || new_az != 0.0f) ? 1u : 0u;

        for (U32 i = 0; i < plan.count; ++i)
        {
            const PspEnvRenderItem& it = plan.items[i];
            if (!it.is_identity || !it.atomic || !it.atomic->geometry) continue;
            PspGeometryWrap* gw = (PspGeometryWrap*)it.atomic->geometry;
            if (!is_jsp_anchorable(gw)) continue;
            if (gw->world_anchor[0] != old_ax ||
                gw->world_anchor[1] != old_ay ||
                gw->world_anchor[2] != old_az)
                continue;
            PspGuGeomData* gu = gw->psp_gu_data;
            uint8_t* base = (uint8_t*)gu;
            const PspGuMeshEntry* entries = (const PspGuMeshEntry*)(base + sizeof(PspGuGeomData));
            for (uint32_t mi = 0; mi < gu->mesh_count; ++mi)
            {
                const PspGuMeshEntry& e = entries[mi];
                const uint32_t stored = psp_gu_stored_vertices(e);
                if (stored == 0u) continue;
                PspGuVertex24* v = (PspGuVertex24*)(base + e.vertex_offset);
                for (uint32_t vi = 0; vi < stored; ++vi)
                {
                    v[vi].x -= dx;
                    v[vi].y -= dy;
                    v[vi].z -= dz;
                }
            }
            gw->world_anchor[0] = new_ax;
            gw->world_anchor[1] = new_ay;
            gw->world_anchor[2] = new_az;
            gw->has_world_anchor = new_has;
            sceKernelDcacheWritebackRange(gu, gw->psp_gu_size);
        }

        plan.world_anchor[0] = new_ax;
        plan.world_anchor[1] = new_ay;
        plan.world_anchor[2] = new_az;
        ++plan.anchor_rebases;
        const uint32_t dt_us = (uint32_t)(platform_time_us() - t0);
        if (dt_us > plan.anchor_max_us) plan.anchor_max_us = dt_us;
        if (plan.anchor_rebases == 1u)
        {
            platform_log("EnvAnchor: unified rebase -> (%.0f,%.0f,%.0f) jsps=%u dt=%uus",
                         (double)new_ax, (double)new_ay, (double)new_az,
                         (unsigned)plan.anchored_jsps, (unsigned)dt_us);
        }
    }
}

__attribute__((optimize("Os")))
void iEnvLoad(iEnv* env, const void* data, U32, S32 dataType)
{
    if (!env || !data) return;

    const xJSPHeader* jsp = (const xJSPHeader*)data;
    if (jsp->idtag[0] == 'J' && jsp->idtag[1] == 'S' && jsp->idtag[2] == 'P' &&
        jsp->idtag[3] == '\0')
    {
        if (dataType == 0)
        {
            RwBBox tmpbbox;
            tmpbbox.sup.x = 1000.0f;  tmpbbox.sup.y = 1000.0f;  tmpbbox.sup.z = 1000.0f;
            tmpbbox.inf.x = -1000.0f; tmpbbox.inf.y = -1000.0f; tmpbbox.inf.z = -1000.0f;

            env->world = RpWorldCreate(&tmpbbox);
            env->jsp = (xJSPHeader*)jsp;

            if (env->jsp->colltree && env->jsp->clump)
            {
                xClumpColl_InstancePointers(env->jsp->colltree, env->jsp->clump);
            }

            build_env_plan(env);
            const PspEnvRenderPlan* plan = find_env_plan(env, env->jsp);
            const xJSPHeaderGC* gc = (const xJSPHeaderGC*)env->jsp;
            platform_log("iEnvLoad: JSP loaded (atomics=%d jspNodes=%u collTris=%u stripVerts=%u plan=%u hidden=%u mergedPeers=%u anchored=%u pvs=%u simpBatches=%u)",
                         env->jsp->clump ? (int)RpClumpGetNumAtomics(env->jsp->clump) : 0,
                         (unsigned)env->jsp->jspNodeCount,
                         env->jsp->colltree ? (unsigned)env->jsp->colltree->numTriangles : 0U,
                         (unsigned)gc->stripVecCount,
                         plan ? (unsigned)plan->count : 0U,
                         plan ? (unsigned)plan->skipped_hidden : 0U,
                         plan ? (unsigned)plan->skipped_merged : 0U,
                         plan ? (unsigned)plan->anchored_jsps : 0U,
                         (plan && plan->pvs) ? (unsigned)((const PspEnvPvsHeader*)plan->pvs)->cell_count : 0U,
                         plan ? (unsigned)plan->simp_count : 0U);
        }
    }
    else
    {
        if (dataType == 0)
        {
            env->jsp = NULL;
        }
        set_bsp_slot(env, dataType, (RpWorld*)data);
    }

    if (dataType == 0)
    {
        env->memlvl = xMemGetBase();
    }
}

void iEnvFree(iEnv* env)
{
    if (!env) return;
    release_env_plan(env);
    psp_shadow_reset();
    psp_gu_on_scene_change();
    psp_model_on_scene_change();
    _rwFrameSyncDirty();

    if (env->world)
    {
        RpWorldDestroy(env->world);
        env->world = NULL;
    }
    if (env->fx)
    {
        RpWorldDestroy(env->fx);
        env->fx = NULL;
    }
    if (env->collision)
    {
        RpWorldDestroy(env->collision);
        env->collision = NULL;
    }
    env->jsp = NULL;
}

void iEnvDefaultLighting(iEnv*) {}
void iEnvLightingBasics(iEnv*, xEnvAsset*) {}

static __attribute__((noinline))
void render_env_simp_batches(const PspEnvRenderPlan& plan, RwCamera* cam,
                             float cam_x, float cam_y, float cam_z,
                             bool kitchen_portals, S32& zbufferon, S32& backcullon)
{
    if (!zbufferon)
    {
        zbufferon = 1;
        RwRenderStateSet(rwRENDERSTATEZWRITEENABLE, (void*)TRUE);
    }
    if (backcullon)
    {
        backcullon = 0;
        RwRenderStateSet(rwRENDERSTATECULLMODE, (void*)rwCULLMODECULLNONE);
    }
    PspSimpBatchRuntime* rts = (PspSimpBatchRuntime*)plan.simp_rt;
    for (U32 bi = 0; bi < plan.simp_count; ++bi)
    {
        PspSimpBatchRuntime& rt = rts[bi];
        if (rt.max_dist_sq > 0.0f)
        {
            const float dx = cam_x - rt.worldSphere.center.x;
            const float dy = cam_y - rt.worldSphere.center.y;
            const float dz = cam_z - rt.worldSphere.center.z;
            if (dx * dx + dy * dy + dz * dz > rt.max_dist_sq)
                continue;
        }
        RwFrustumTestResult fr = RwCameraFrustumTestSphere(cam, &rt.worldSphere);
        if (fr == rwSPHEREOUTSIDE) continue;
        if (psp_gu_env_group_occluded(cam, rt.worldSphere, 1)) continue;
        if (kitchen_portals && psp_gu_kitchen_portal_occludes(rt.worldSphere))
            continue;
        psp_gu_render_static_batch(&rt.gw, rt.worldSphere, (fr == rwSPHEREINSIDE) ? 1 : 0);
        psp_gu_note_simp_batch_draw();
    }
}

static __attribute__((noinline, cold, optimize("Os")))
void render_env_clump_fallback(RpClump* clump, xJSPNodeInfo* nodeInfo, U32 nodeCount,
                               RwCamera* cam, S32& backcullon, S32& zbufferon)
{
    U32 nodeIdx = 0;
    RwLLLink* cur = rwLinkListGetFirstLLLink(&clump->atomicList);
    RwLLLink* end = rwLinkListGetTerminator(&clump->atomicList);

    while (cur != end)
    {
        RpAtomic* apAtom = rwLLLinkGetData(cur, RpAtomic, inClumpLink);
        S32 nflags = (nodeInfo && nodeIdx < nodeCount) ? nodeInfo[nodeIdx].nodeFlags : 0;

        if (apAtom && (RpAtomicGetFlags(apAtom) & rpATOMICRENDER))
        {
            RwFrame* frame = RpAtomicGetFrame(apAtom);
            RwMatrix* ltm = frame ? &frame->ltm : NULL;

            int pre_cls = -1;
            bool visible = true;
            if (cam)
            {
                RwSphere sph = apAtom->boundingSphere;
                if (ltm && !env_mat_is_identity(ltm)) transform_env_sphere(sph, *ltm);
                apAtom->worldBoundingSphere = sph;
                if (sph.radius > 0.0f)
                {
                    RwFrustumTestResult fr = RwCameraFrustumTestSphere(cam, &sph);
                    if (fr == rwSPHEREOUTSIDE)
                    {
                        visible = false;
                    }
                    else
                    {
                        pre_cls = (fr == rwSPHEREINSIDE) ? 1 : 0;
                    }
                }
            }
            else
            {
                visible = !iModelCull(apAtom, ltm);
            }

            if (visible)
            {
                if (backcullon)
                {
                    if (nflags & 0x4)
                    {
                        backcullon = 0;
                        RwRenderStateSet(rwRENDERSTATECULLMODE, (void*)rwCULLMODECULLNONE);
                    }
                }
                else
                {
                    if (!(nflags & 0x4))
                    {
                        backcullon = 1;
                        RwRenderStateSet(rwRENDERSTATECULLMODE, (void*)rwCULLMODECULLBACK);
                    }
                }

                if (zbufferon)
                {
                    if (nflags & 0x2)
                    {
                        zbufferon = 0;
                        RwRenderStateSet(rwRENDERSTATEZWRITEENABLE, (void*)FALSE);
                    }
                }
                else
                {
                    if (!(nflags & 0x2))
                    {
                        zbufferon = 1;
                        RwRenderStateSet(rwRENDERSTATEZWRITEENABLE, (void*)TRUE);
                    }
                }

                if (!apAtom->renderCallBack || apAtom->renderCallBack == AtomicDefaultRenderCallBack)
                {
                    psp_gu_render_atomic_ex(apAtom, ltm, pre_cls);
                }
                else
                {
                    apAtom->renderCallBack(apAtom);
                }
            }
        }

        cur = rwLLLinkGetNext(cur);
        ++nodeIdx;
    }
}

void iEnvRender(iEnv* env)
{
    if (!env) return;

    RwRenderStateSet(rwRENDERSTATESRCBLEND, (void*)rwBLENDSRCALPHA);
    RwRenderStateSet(rwRENDERSTATEDESTBLEND, (void*)rwBLENDINVSRCALPHA);
    RwRenderStateSet(rwRENDERSTATEVERTEXALPHAENABLE, (void*)TRUE);

    if (env->jsp && env->jsp->clump)
    {
        psp_gu_static_world_begin();
        RpClump* clump = env->jsp->clump;
        xJSPNodeInfo* nodeInfo = env->jsp->jspNodeList;
        U32 nodeCount = env->jsp->jspNodeCount;

        S32 backcullon = 1;
        S32 zbufferon = 1;
        RwRenderStateSet(rwRENDERSTATECULLMODE, (void*)rwCULLMODECULLBACK);
        RwRenderStateSet(rwRENDERSTATEZWRITEENABLE, (void*)TRUE);

        RwCamera* cam = RwCameraGetCurrentCamera();
        const PspEnvRenderPlan* plan = find_env_plan(env, env->jsp);
        if (plan)
        {
            const bool kitchen_portals = psp_gu_kitchen_portals_active();
            const PspEnvRenderItem* items = plan->items;
            const U32 count = plan->count;
            const uint32_t* pvs_row = NULL;
            const U32 pvs_node_count = plan->pvs
                ? ((const PspEnvPvsHeader*)plan->pvs)->node_count : 0u;
            float cam_x = 0.0f, cam_y = 0.0f, cam_z = 0.0f;
            if (cam)
            {
                const RwFrame* cf = (const RwFrame*)cam->object.object.parent;
                if (cf)
                {
                    cam_x = cf->ltm.pos.x;
                    cam_y = cf->ltm.pos.y;
                    cam_z = cf->ltm.pos.z;
                    if (plan->pvs)
                        pvs_row = psp_env_pvs_row((const PspEnvPvsHeader*)plan->pvs, cam_x, cam_y, cam_z);
                }
                for (U32 i = 0; i < plan->group_count; ++i)
                {
                    PspEnvRenderGroup& group = plan->groups[i];
                    group.visibility = psp_gu_env_group_visibility(cam, group.bound, group.count);
                    if (group.visibility != rwSPHEREOUTSIDE &&
                        psp_gu_env_group_occluded(cam, group.bound, group.count))
                        group.visibility = rwSPHEREOUTSIDE;
                }
            }
            for (U32 i = 0; i < count; ++i)
            {
                const PspEnvRenderItem& it = items[i];
                if (pvs_row && it.node_idx < pvs_node_count && !psp_env_pvs_visible(pvs_row, it.node_idx))
                {
                    psp_gu_note_pvs_reject();
                    continue;
                }
                const RwFrustumTestResult group_result = cam && it.group != NO_GROUP ?
                    plan->groups[it.group].visibility : rwSPHEREBOUNDARY;
                if (group_result == rwSPHEREOUTSIDE) continue;

                int pre_cls = -1;
                bool visible = true;
                if (cam)
                {
                    if (it.worldSphere.radius > 0.0f)
                    {
                        RwFrustumTestResult fr = group_result == rwSPHEREINSIDE ?
                            psp_gu_env_inside_sphere_result(cam, it.worldSphere) :
                            RwCameraFrustumTestSphere(cam, &it.worldSphere);
                        if (fr == rwSPHEREOUTSIDE)
                        {
                            visible = false;
                        }
                        else
                        {
                            pre_cls = (fr == rwSPHEREINSIDE) ? 1 : 0;
                        }
                    }
                    if (!visible) continue;
                    if (kitchen_portals && it.is_identity && it.is_default_cb &&
                        psp_gu_kitchen_portal_occludes(it.worldSphere))
                        continue;
                }

                RpAtomic* apAtom = it.atomic;
                if (!(RpAtomicGetFlags(apAtom) & rpATOMICRENDER)) continue;

                if (cam)
                {
                    apAtom->worldBoundingSphere = it.worldSphere;
                }
                else
                {
                    if (iModelCull(apAtom, (RwMatrix*)it.ltm)) continue;
                    if (kitchen_portals && it.is_identity && it.is_default_cb &&
                        psp_gu_kitchen_portal_occludes(it.worldSphere))
                        continue;
                }

                const uint8_t nflags = it.nflags_state;
                if (backcullon)
                {
                    if (nflags & 0x4)
                    {
                        backcullon = 0;
                        RwRenderStateSet(rwRENDERSTATECULLMODE, (void*)rwCULLMODECULLNONE);
                    }
                }
                else
                {
                    if (!(nflags & 0x4))
                    {
                        backcullon = 1;
                        RwRenderStateSet(rwRENDERSTATECULLMODE, (void*)rwCULLMODECULLBACK);
                    }
                }

                if (zbufferon)
                {
                    if (nflags & 0x2)
                    {
                        zbufferon = 0;
                        RwRenderStateSet(rwRENDERSTATEZWRITEENABLE, (void*)FALSE);
                    }
                }
                else
                {
                    if (!(nflags & 0x2))
                    {
                        zbufferon = 1;
                        RwRenderStateSet(rwRENDERSTATEZWRITEENABLE, (void*)TRUE);
                    }
                }

                if (it.is_default_cb)
                {
                    if (it.is_identity)
                        psp_gu_render_env_atomic(apAtom, pre_cls);
                    else
                        psp_gu_render_atomic_ex(apAtom, it.ltm, pre_cls);
                }
                else
                {
                    apAtom->renderCallBack(apAtom);
                }
            }

            // Render offline-merged static SIMP batches (PSB1) inside the same world-space pass.
            // Match xModelBucket_RenderOpaque default cull state: rwCULLMODECULLNONE (single-sided
            // decorative props like GL01 barrel_fence caution tape rely on double-sided rendering).
            if (plan->simp_rt && plan->simp_count > 0 && cam)
            {
                render_env_simp_batches(*plan, cam, cam_x, cam_y, cam_z,
                                        kitchen_portals, zbufferon, backcullon);
            }
        }
        else
        {
            render_env_clump_fallback(clump, nodeInfo, nodeCount, cam, backcullon, zbufferon);
        }

        psp_gu_static_world_end();
        if (!zbufferon) RwRenderStateSet(rwRENDERSTATEZWRITEENABLE, (void*)TRUE);
        if (!backcullon) RwRenderStateSet(rwRENDERSTATECULLMODE, (void*)rwCULLMODECULLBACK);
    }
}

void iEnvShutdown(void)
{
    s_active_simp_batch = NULL;
    for (int i = 0; i < 2; ++i)
        clear_env_plan(s_env_plans[i]);
}

extern "C" int psp_port_simp_is_merged(unsigned int asset_id)
{
    return psp_simp_batch_contains_id(s_active_simp_batch, (uint32_t)asset_id) ? 1 : 0;
}

void iEnvEndRenderFX(iEnv*) {}
