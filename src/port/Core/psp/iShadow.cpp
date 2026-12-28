#include "psp_shadow.h"
#include "rw_psp_internal.h"
#include "xShadow.h"
#include "xShadowSimple.h"
#include "zGlobals.h"
#include "zBase.h"
#include <string.h>
#include <math.h>
extern "C" {
#include "platform.h"
}

// Original engine projection, renamed only in the staged PSP source.
void psp_shadow_project_now(RwRaster*, F32, xMat4x3*, F32, F32, xShadowCache*, S32, xEnt*);

namespace {
const RwRenderState states[11] = {
    rwRENDERSTATETEXTURERASTER, rwRENDERSTATETEXTUREADDRESS,
    rwRENDERSTATETEXTUREFILTER, rwRENDERSTATEZTESTENABLE,
    rwRENDERSTATEZWRITEENABLE, rwRENDERSTATECULLMODE,
    rwRENDERSTATEVERTEXALPHAENABLE, rwRENDERSTATESRCBLEND,
    rwRENDERSTATEDESTBLEND, rwRENDERSTATESHADEMODE, rwRENDERSTATEFOGENABLE
};
struct Projection {
    RwRaster* raster;
    float factor, radius, height;
    xMat4x3 mat; // caller frequently passes a stack matrix
    xShadowCache* cache;
    xEnt* owner;
    int fill;
};
struct ProjectCache {
    xShadowCache* cache;
    xVec3 pos;
    float radius, height;
    unsigned frame;
    bool valid;
};
struct SimpleCache {
    xShadowSimpleCache* cache;
    unsigned frame;
    bool active;
    bool pending, selected;
    unsigned requested;
    xEnt* last_receiver;
    bool has_receiver_mat;
    xMat4x3 last_receiver_mat;
};
Projection queue[32];
ProjectCache projected[16]; // engine pool has sixteen caches
SimpleCache simple[128];
xShadowSimpleCache* simple_keys[128];
unsigned simple_count;
xShadowCache transient_cache; // Tiki helmet passes a temporary stack cache
unsigned count, frame, queries, outside_queries;
bool collecting;
unsigned total_queued, total_drawn, total_fills, total_simple, total_deferred, overflows;

float distance2(const xVec3& a, const xVec3& b)
{
    float x=a.x-b.x, y=a.y-b.y, z=a.z-b.z;
    return x*x+y*y+z*z;
}
bool vec3_close(const xVec3& a, const xVec3& b)
{
    return fabsf(a.x-b.x)<=1e-5f && fabsf(a.y-b.y)<=1e-5f && fabsf(a.z-b.z)<=1e-5f;
}
bool mat_close(const xMat4x3& a, const xMat4x3& b)
{
    return vec3_close(a.right,b.right) && vec3_close(a.up,b.up) &&
           vec3_close(a.at,b.at) && vec3_close(a.pos,b.pos);
}
SimpleCache* simple_state(xShadowSimpleCache* cache, bool create = true)
{
    for (unsigned i=0; i<simple_count; ++i)
        if (simple_keys[i] == cache) return &simple[i];
    if (!create) return NULL;
    unsigned idx;
    if (simple_count < 128u) {
        idx = simple_count++;
    } else {
        // LRU eviction: prefer inactive entries first so distant/despawned casters
        // never permanently saturate the table and bypass the 4-raycast/frame budget.
        unsigned best_inactive = 128u;
        unsigned best_any = 0u;
        for (unsigned i=0; i<128u; ++i) {
            if (!simple[i].active) {
                if (best_inactive == 128u || frame - simple[i].frame > frame - simple[best_inactive].frame)
                    best_inactive = i;
            }
            if (frame - simple[i].frame > frame - simple[best_any].frame)
                best_any = i;
        }
        idx = (best_inactive < 128u) ? best_inactive : best_any;
        memset(&simple[idx], 0, sizeof(SimpleCache));
    }
    simple_keys[idx] = cache;
    simple[idx].cache = cache;
    simple[idx].frame = frame;
    simple[idx].active = true;
    return &simple[idx];
}
bool refresh_projection(const Projection& p)
{
    ProjectCache* s=NULL;
    for (unsigned i=0; i<16; ++i)
        if (projected[i].cache == p.cache) { s=&projected[i]; break; }
    if (!s) return true;
    // A cached patch has a fixed world-space footprint. Refill on movement;
    // periodic refresh also discovers platforms entering a stationary shadow.
    bool refill=p.fill || !s->valid || distance2(s->pos,p.mat.pos)>0.01f ||
                s->radius!=p.radius || s->height!=p.height || frame-s->frame>=8u;
    if (refill) {
        s->pos=p.mat.pos; s->radius=p.radius; s->height=p.height;
        s->frame=frame; s->valid=true;
    }
    return refill;
}
void draw_scoped(Projection& p)
{
    if (!p.raster || p.factor<=0.0f) return;
    int fill=(!p.cache || refresh_projection(p)) ? 1 : 0;
    total_fills+=fill;
    psp_shadow_project_now(p.raster,p.factor,&p.mat,p.radius,p.height,
                          p.cache ? p.cache : &transient_cache,fill,p.owner);
    ++total_drawn;
}
void draw(Projection& p)
{
    if (!p.raster || p.factor<=0.0f) return;
    PspShadowRenderScope scope;
    draw_scoped(p);
}
}

PspShadowRenderScope::PspShadowRenderScope(unsigned int depth_offset)
{
    memset(saved,0,sizeof(saved));
    for (unsigned i=0;i<11;++i) RwRenderStateGet(states[i],&saved[i]);
    previous_depth=psp_gu_shadow_depth_offset(depth_offset);
    RwRenderStateSet(rwRENDERSTATEZTESTENABLE,(void*)1);
    RwRenderStateSet(rwRENDERSTATEZWRITEENABLE,(void*)0);
    RwRenderStateSet(rwRENDERSTATECULLMODE,(void*)rwCULLMODECULLNONE);
}
PspShadowRenderScope::~PspShadowRenderScope()
{
    // Raster bind changes filter/wrap too: restore it before those states.
    for (unsigned i=0;i<11;++i) RwRenderStateSet(states[i],saved[i]);
    psp_gu_shadow_depth_offset(previous_depth);
}
void psp_shadow_reset()
{
    psp_shadow_surface_reset();
    memset(projected,0,sizeof(projected));
    memset(simple,0,sizeof(simple));
    memset(simple_keys,0,sizeof(simple_keys));
    simple_count=0;
    count=frame=queries=outside_queries=0; collecting=false;
    total_queued=total_drawn=total_fills=total_simple=total_deferred=overflows=0;
}
void psp_shadow_begin_frame()
{
    psp_shadow_surface_begin_frame();
    count=queries=outside_queries=0; ++frame; collecting=true;
    // Choose ordinary refreshes from the previous frame before walking the
    // caster list. Oldest requests win, so list order cannot starve NPCs.
    bool any_pending=false;
    for (unsigned i=0;i<simple_count;++i) {
        simple[i].selected=false;
        if (simple[i].pending && frame-simple[i].requested<=1u) any_pending=true;
    }
    if (!any_pending) return;
    for (unsigned n=0;n<4;++n) {
        SimpleCache* best=NULL;
        for (unsigned i=0;i<simple_count;++i) {
            SimpleCache& s=simple[i];
            if (!s.pending || s.selected || frame-s.requested>1u) continue;
            if (!best || frame-s.frame>frame-best->frame) best=&s;
        }
        if (!best) break;
        best->selected=true;
    }
}
void psp_shadow_flush()
{
    collecting=false;
    if (count>0u) {
        PspShadowRenderScope scope;
        for (unsigned i=0;i<count;++i) {
            if (i>0u) {
                RwRenderStateSet(rwRENDERSTATEZTESTENABLE,(void*)1);
                RwRenderStateSet(rwRENDERSTATEZWRITEENABLE,(void*)0);
                RwRenderStateSet(rwRENDERSTATECULLMODE,(void*)rwCULLMODECULLNONE);
            }
            draw_scoped(queue[i]);
        }
    }
    count=0;
    if (frame==30u || (frame && frame%300u==0u))
        platform_log("Shadow: frame=%u queued=%u drawn=%u fills=%u simple_queries=%u deferred=%u overflow=%u",
                     frame,total_queued,total_drawn,total_fills,total_simple,total_deferred,overflows);
}
void psp_shadow_forget(xShadowCache* cache)
{
    for (unsigned i=0;i<16;++i)
        if (projected[i].cache==cache) memset(&projected[i],0,sizeof(projected[i]));
    for (unsigned i=0;i<count;)
        if (queue[i].cache==cache) queue[i]=queue[--count]; else ++i;
}
void psp_shadow_cache_reserved(xShadowCache* cache)
{
    psp_shadow_forget(cache);
    for (unsigned i=0;i<16;++i) if (!projected[i].cache) {
        projected[i].cache=cache;
        projected[i].valid=false;
        break;
    }
}
void NPCC_RenderProjTexture(RwRaster* rast,F32 factor,xMat4x3* mat,F32 radius,F32 height,
                           xShadowCache* cache,S32 fillCache,xEnt* ent)
{
    if (!mat || !cache || !rast || factor<=0.0f) return;
    Projection p={rast,factor,radius,height,*mat,cache,ent,fillCache};
    // Only caches reserved from the engine pool outlive the caller. In
    // particular, lovey Tiki uses xShadowCache on its stack. Refill those
    // projections into a single owned scratch cache when the queue drains.
    bool persistent=false;
    for (unsigned i=0;i<16;++i) if (projected[i].cache==cache) persistent=true;
    if (!persistent) { p.cache=NULL; p.fill=1; }
    if (!collecting) { draw(p); return; } // post-opaque hazards / extra effects
    for (unsigned i=0;i<count;++i)
        if (p.cache && queue[i].cache==p.cache) {
            p.fill|=queue[i].fill; queue[i]=p; return;
        }
    if (count<32u) { queue[count++]=p; ++total_queued; }
    else ++overflows; // never render early or spill into heap
}
float psp_shadow_fade(xShadowSimpleCache* cache,xEnt* ent)
{
    if (!ent || !ent->model || !ent->model->Mat) return 0.0f;
    if (ent->baseType==eBaseTypePlayer || ent->baseType==eBaseTypeBoulder) return 1.0f;
    float start2=196.0f, end2=324.0f, release2=361.0f;
    if (ent->baseType==eBaseTypePickup) {
        // Pickups (e.g. 55 shiny objects in DB04) only need simple blob shadows close to camera.
        start2=36.0f; end2=64.0f; release2=81.0f;
    } else if (ent->baseType==eBaseTypeNPC && psp_gu_is_crowd_mode()) {
        // Under heavy robot crowd mode (e.g. DB04), tighten flying NPC shadow fade to 10..13m.
        start2=100.0f; end2=169.0f; release2=196.0f;
    }
    xVec3 eye=*(xVec3*)&globals.camera.mat.pos;
    float d2=distance2(eye,*(xVec3*)&ent->model->Mat->pos);
    SimpleCache* s=simple_state(cache, d2 < release2);
    // The alpha reaches zero at sqrt(end2), before the sqrt(release2) release threshold.
    if (s) {
        if (s->active && d2>=release2) s->active=false;
        else if (!s->active && d2<=end2) s->active=true;
        if (!s->active) return 0.0f;
    }
    if (d2>=end2) return 0.0f;
    if (d2<=start2) return 1.0f;
    return (end2-d2)/(end2-start2);
}
bool psp_shadow_refresh_simple(xShadowSimpleCache* cache,xEnt* ent,bool outside)
{
    SimpleCache* s=simple_state(cache);
    bool first=(cache->flags&4)!=0;
    unsigned age=s ? frame-s->frame : 30u;
    float d2=distance2(cache->pos,*(xVec3*)&ent->model->Mat->pos);
    bool player=ent->baseType==eBaseTypePlayer;
    bool boulder=ent->baseType==eBaseTypeBoulder;
    bool missing=cache->shadowHeight==1e38f;
    bool receiver_moving=false;
    if (cache->castOnEnt) {
        if (!s || s->last_receiver!=cache->castOnEnt || !s->has_receiver_mat ||
            !cache->castOnEnt->model || !cache->castOnEnt->model->Mat ||
            !mat_close(*(const xMat4x3*)cache->castOnEnt->model->Mat,s->last_receiver_mat)) {
            receiver_moving=true;
        }
    }
    bool need=first || outside || d2>(player ? 0.0025f : 0.04f) ||
              age>=((missing || receiver_moving) ? 4u : 90u);
    if (!need) { if (s) s->pending=false; return false; }
    if (s) { s->pending=true; s->requested=frame; }
    // New casters, the player, and boulders never wait. Edge crossings (outside)
    // get up to 2 immediate raycasts/frame so crowded open arenas (e.g. SM01)
    // cannot trigger unbounded per-frame raycast spikes; extras queue fairly.
    if (!first && !player && !boulder && s && !s->selected)
    {
        if (!outside || outside_queries>=2u)
        { ++total_deferred; return false; }
    }
    if (!first && !player && !boulder && outside && (!s || !s->selected))
        ++outside_queries;
    ++queries; ++total_simple;
    if (s) { s->frame=frame; s->pending=s->selected=false; }
    return true;
}
void psp_shadow_sync_receiver(xShadowSimpleCache* cache)
{
    if (!cache) return;
    SimpleCache* s=simple_state(cache);
    if (!s) return;
    s->last_receiver=cache->castOnEnt;
    if (cache->castOnEnt && cache->castOnEnt->model && cache->castOnEnt->model->Mat) {
        s->last_receiver_mat=*(const xMat4x3*)cache->castOnEnt->model->Mat;
        s->has_receiver_mat=true;
    } else {
        s->has_receiver_mat=false;
    }
}
