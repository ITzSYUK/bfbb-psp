#include "psp_shadow.h"
#include "psp_shadow_clip.h"
#include "psp_clump_collide.h"
#include "xShadowSimple.h"
#include "xClumpColl.h"
#include "xJSP.h"
#include "zGlobals.h"
#include "iModel.h"
#include <math.h>
#include <stdint.h>
#include <string.h>
extern "C" {
#include "platform.h"
#ifdef PSP
void psp_gu_draw_world_shadow_tris(const void* bf_verts, unsigned count,
                                   float minx, float miny, float minz,
                                   float maxx, float maxy, float maxz);
#endif
}

xModelInstance* psp_shadow_receiver_model(xEnt* ent, bool* out_allow_skinned);

namespace {
// Dense authored props (HB02 furniture, HB01 shells) exceed 64 receiver faces.
// Fixed capacity keeps gathering and submission free of in-frame allocations.
const unsigned kPatches=64, kSlots=64, kTris=128, kMaxDecorTris=48, kVertices=4092, kClipPool=4096;
const unsigned kMaxNpcFillsPerFrame=2u;
const unsigned kInvertedCollCache=32u;
const float kMinNormalY=0.42f; // ~65 deg max slope: rejects walls/doors (e.g. MNU3 pineapple door)
struct InvertedCollEntry { const RpGeometry* geom; bool inverted; };
InvertedCollEntry inverted_coll_cache[kInvertedCollCache];
unsigned inverted_coll_count;

// Some authored collision meshes (notably KF01-KF05 kelp_leaf_bouncer_coll) have
// inside-out triangle winding (negative signed volume; top faces point down and
// bottom cap points up), which sends downward shadow rays to the underside below
// the visible surface. Detect this once per RpGeometry* and fall back to ent->model.
bool is_inverted_coll_geometry(const RpGeometry* geom)
{
    if(!geom || !geom->triangles || geom->numTriangles<=0 ||
       !geom->morphTarget || !geom->morphTarget[0].verts || geom->numVertices<=0)
        return false;
    for(unsigned i=0;i<inverted_coll_count;++i) {
        if(inverted_coll_cache[i].geom==geom) return inverted_coll_cache[i].inverted;
    }
    const RwV3d* verts=geom->morphTarget[0].verts;
    const int nverts=geom->numVertices;
    const int ntris=geom->numTriangles;
    float signed_vol6=0.0f;
    float up_y_sum=0.0f, dn_y_sum=0.0f;
    unsigned up_cnt=0u, dn_cnt=0u;
    const float min_ny_sq=kMinNormalY*kMinNormalY;
    for(int ti=0;ti<ntris;++ti) {
        const RpTriangle& t=geom->triangles[ti];
        const int i0=t.vertIndex[0], i1=t.vertIndex[1], i2=t.vertIndex[2];
        if(i0<0 || i0>=nverts || i1<0 || i1>=nverts || i2<0 || i2>=nverts) continue;
        const RwV3d& a=verts[i0];
        const RwV3d& b=verts[i1];
        const RwV3d& c=verts[i2];
        const float e1x=b.x-a.x, e1y=b.y-a.y, e1z=b.z-a.z;
        const float e2x=c.x-a.x, e2y=c.y-a.y, e2z=c.z-a.z;
        const float cx=e1y*e2z-e1z*e2y;
        const float cy=e1z*e2x-e1x*e2z;
        const float cz=e1x*e2y-e1y*e2x;
        signed_vol6+=a.x*cx+a.y*cy+a.z*cz;
        const float n2=cx*cx+cy*cy+cz*cz;
        if(n2>1e-12f && (cy*cy>=min_ny_sq*n2)) {
            const float my=(a.y+b.y+c.y)*(1.0f/3.0f);
            if(cy>0.0f) { up_y_sum+=my; ++up_cnt; }
            else { dn_y_sum+=my; ++dn_cnt; }
        }
    }
    const bool inverted=(signed_vol6<-0.3f && up_cnt>0u && dn_cnt>0u &&
                         up_y_sum*(float)dn_cnt<dn_y_sum*(float)up_cnt);
    if(inverted_coll_count<kInvertedCollCache) {
        inverted_coll_cache[inverted_coll_count].geom=geom;
        inverted_coll_cache[inverted_coll_count].inverted=inverted;
        ++inverted_coll_count;
    }
    return inverted;
}
struct SurfaceTri { xVec3 v[3],normal; };
struct ClippedVert { float x,y,z,u,v; };
#ifdef PSP
// Exact BfVertex layout (24 B vs 36 B RwIm3DVertex): saves 48 KiB .bss and submits directly to GU.
struct ShadowVertex { float u,v; uint32_t color; float x,y,z; };
#else
typedef RwIm3DVertex ShadowVertex;
#endif
struct MatPose { xVec3 right,up,at,pos; };
struct Patch {
    xShadowSimpleCache* key;
    xEnt* receiver;
    RpAtomic* model;
    RwMatrix* matrix;
    MatPose fill_pose;
    MatPose clip_pose;
    xVec3 center;
    xVec3 clip_corner[4];
    unsigned scene,used,filled,count,local_count;
    unsigned clip_start,clip_count,clip_gen;
    float reach,height,clip_height;
    bool valid,has_fill_pose,clip_valid,clip_has_receiver,clip_has_pose;
    SurfaceTri tri[kTris];
};
struct PatchSlot { xShadowSimpleCache* key; unsigned used; };
struct Span {
    RwRaster* raster;
    unsigned start,count;
    float minx,miny,minz,maxx,maxy,maxz;
};
Patch patches[kPatches];
PatchSlot patch_slots[kPatches];
ShadowVertex vertices[kVertices];
ClippedVert clip_pool[kClipPool];
Span spans[kSlots];
unsigned frame,vertex_count,span_count,clip_pool_used,clip_pool_gen,clip_pool_reset_frame,frame_npc_fills;
unsigned builds,hits,clip_hits,input_tris,output_tris,patch_overflow,batch_overflow;
PspShadowSurfaceFrame frame_stats;
bool profile_frame, reject_bounds;

void height_window(float shadow_height,float caster_y,float reach,float& min_y,float& max_y)
{
    float band=0.22f+reach*0.20f;
    if(band>0.45f) band=0.45f;
    min_y=shadow_height-band;
    max_y=shadow_height+band;
    float ceiling=caster_y+0.25f;
    if(max_y>ceiling) max_y=ceiling;
}
struct Gather { Patch* patch; bool local; float min_x,max_x,min_y,max_y,min_z,max_z; };
RpCollisionTriangle* collect(RpIntersection*,RpWorldSector*,RpCollisionTriangle* t,F32,void* data)
{
    Gather* g=(Gather*)data;
    Patch* p=g->patch;
    xVec3 n=*(xVec3*)&t->normal;
    float tmin=1e38f,tmax=-1e38f;
    float xmin=1e38f,xmax=-1e38f,zmin=1e38f,zmax=-1e38f;
    if(g->local) {
        xVec3 world;
        xMat3x3RMulVec(&world,(xMat3x3*)p->matrix,&n);
        const float n2=world.x*world.x+world.y*world.y+world.z*world.z;
        if(world.y<=0.0f || n2<=1e-12f || world.y*world.y<(kMinNormalY*kMinNormalY)*n2) return t;
        for(unsigned i=0;i<3;++i) {
            xVec3 wv;
            xMat4x3Toworld(&wv,(xMat4x3*)p->matrix,(xVec3*)t->vertices[i]);
            if(wv.x<xmin) xmin=wv.x;
            if(wv.x>xmax) xmax=wv.x;
            if(wv.y<tmin) tmin=wv.y;
            if(wv.y>tmax) tmax=wv.y;
            if(wv.z<zmin) zmin=wv.z;
            if(wv.z>zmax) zmax=wv.z;
        }
    } else {
        if(n.y<kMinNormalY) return t;
        for(unsigned i=0;i<3;++i) {
            const xVec3* v=(const xVec3*)t->vertices[i];
            if(v->x<xmin) xmin=v->x;
            if(v->x>xmax) xmax=v->x;
            if(v->y<tmin) tmin=v->y;
            if(v->y>tmax) tmax=v->y;
            if(v->z<zmin) zmin=v->z;
            if(v->z>zmax) zmax=v->z;
        }
    }
    if(tmax<g->min_y || tmin>g->max_y) return t;
    if(reject_bounds &&
       (xmax<g->min_x || xmin>g->max_x || zmax<g->min_z || zmin>g->max_z)) {
        ++frame_stats.bounds_rejects;
        return t;
    }
    ++input_tris;
    if(p->count==kTris) { ++patch_overflow; return NULL; }
    SurfaceTri& dst=p->tri[p->count++];
    for(unsigned i=0;i<3;++i) dst.v[i]=*(xVec3*)t->vertices[i];
    dst.normal=n;
    return t;
}
RpCollisionTriangle* collect_model(RpIntersection* i,RpCollisionTriangle* t,F32 d,void* data)
{ return collect(i,NULL,t,d,data); }

#ifndef PSP_SHADOW_SURFACE_TEST_HOOK
#define PSP_SHADOW_SURFACE_TEST_HOOK(tree) do {} while (0)
#endif

// Single-pass BSP shadow-receiver gather that prioritizes collidable (flags & 4)
// triangles over non-collidable decorative layers (flags == 8 without bit 4).
// Decorative shells are still gathered (up to kMaxDecorTris) so non-colliding
// snow/ground tops receive shadows, while preventing double-layered dense arenas
// (e.g. SM01 sand_jfflds over rock_sand_mtn_purple) from overflowing kTris=128.
void gather_world_shadow_tris(const xClumpCollBSPTree* tree,
                              Patch* p,
                              float min_x, float min_y, float min_z,
                              float max_x, float max_y, float max_z,
                              float xz_min_x, float xz_max_x,
                              float xz_min_z, float xz_max_z)
{
    if(!tree || !tree->triangles || tree->numTriangles==0u) return;

    const float bmin[3]={min_x,min_y,min_z};
    const float bmax[3]={max_x,max_y,max_z};
    const float min_ny_sq=kMinNormalY*kMinNormalY;
    unsigned decor_count=0u;
    int last_decor_idx=-1;
    bool slot_is_decor[kTris];
    for(unsigned i=0;i<p->count;++i) slot_is_decor[i]=false;

    struct BoxNode { uint32_t type; uint32_t index; };
    BoxNode stack[40];
    int sp=0;
    uint32_t cur_type=tree->branchNodes ? 2u : 1u;
    uint32_t cur_idx=0u;

    for(;;)
    {
        if(cur_type==1u)
        {
            const xClumpCollBSPTriangle* tris=tree->triangles+cur_idx;
            for(;;)
            {
                const uint8_t flags=tris->flags;
                if(flags & 8u)
                {
                    const bool is_coll=(flags & 4u)!=0u;
                    if(!is_coll && decor_count>=kMaxDecorTris)
                    {
                        if(!(flags & 0x1u)) break;
                        ++tris;
                        continue;
                    }
                    const float v0x=tris->v.p[0].x;
                    const float v0y=tris->v.p[0].y;
                    const float v0z=tris->v.p[0].z;
                    const int flip=(flags & 0x2u)!=0u;
                    const float v1x=tris->v.p[flip ? 2 : 1].x;
                    const float v1y=tris->v.p[flip ? 2 : 1].y;
                    const float v1z=tris->v.p[flip ? 2 : 1].z;
                    const float v2x=tris->v.p[flip ? 1 : 2].x;
                    const float v2y=tris->v.p[flip ? 1 : 2].y;
                    const float v2z=tris->v.p[flip ? 1 : 2].z;

                    const float ymin=v0y<v1y ? (v0y<v2y ? v0y : v2y) : (v1y<v2y ? v1y : v2y);
                    const float ymax=v0y>v1y ? (v0y>v2y ? v0y : v2y) : (v1y>v2y ? v1y : v2y);
                    if(ymax>=min_y && ymin<=max_y)
                    {
                        const float e1x=v1x-v0x, e1y=v1y-v0y, e1z=v1z-v0z;
                        const float e2x=v2x-v0x, e2y=v2y-v0y, e2z=v2z-v0z;
                        const float nx=e1y*e2z-e1z*e2y;
                        const float ny=e1z*e2x-e1x*e2z;
                        const float nz=e1x*e2y-e1y*e2x;
                        const float n2=nx*nx+ny*ny+nz*nz;
                        if(ny>0.0f && n2>1e-12f && (ny*ny>=min_ny_sq*n2))
                        {
                            bool ok=true;
                            if(reject_bounds)
                            {
                                const float xmin=v0x<v1x ? (v0x<v2x ? v0x : v2x) : (v1x<v2x ? v1x : v2x);
                                const float xmax=v0x>v1x ? (v0x>v2x ? v0x : v2x) : (v1x>v2x ? v1x : v2x);
                                const float zmin=v0z<v1z ? (v0z<v2z ? v0z : v2z) : (v1z<v2z ? v1z : v2z);
                                const float zmax=v0z>v1z ? (v0z>v2z ? v0z : v2z) : (v1z>v2z ? v1z : v2z);
                                if(xmax<xz_min_x || xmin>xz_max_x || zmax<xz_min_z || zmin>xz_max_z)
                                {
                                    ++frame_stats.bounds_rejects;
                                    ok=false;
                                }
                            }
                            if(ok)
                            {
                                ++input_tris;
                                unsigned dst_idx=0u;
                                if(p->count<kTris)
                                {
                                    dst_idx=p->count++;
                                    slot_is_decor[dst_idx]=!is_coll;
                                    if(!is_coll) { ++decor_count; last_decor_idx=(int)dst_idx; }
                                }
                                else if(is_coll && last_decor_idx>=0)
                                {
                                    dst_idx=(unsigned)last_decor_idx;
                                    slot_is_decor[dst_idx]=false;
                                    if(decor_count>0u) --decor_count;
                                    last_decor_idx=-1;
                                    for(int k=(int)dst_idx-1;k>=(int)p->local_count;--k)
                                    {
                                        if(slot_is_decor[k]) { last_decor_idx=k; break; }
                                    }
                                }
                                else
                                {
                                    ++patch_overflow;
                                    return;
                                }
                                const float inv_n=1.0f/sqrtf(n2);
                                SurfaceTri& dst=p->tri[dst_idx];
                                dst.v[0].x=v0x; dst.v[0].y=v0y; dst.v[0].z=v0z;
                                dst.v[1].x=v1x; dst.v[1].y=v1y; dst.v[1].z=v1z;
                                dst.v[2].x=v2x; dst.v[2].y=v2y; dst.v[2].z=v2z;
                                dst.normal.x=nx*inv_n; dst.normal.y=ny*inv_n; dst.normal.z=nz*inv_n;
                            }
                        }
                    }
                }
                if(!(flags & 0x1u)) break;
                ++tris;
            }
            if(sp==0) return;
            --sp;
            cur_type=stack[sp].type;
            cur_idx=stack[sp].index;
        }
        else
        {
            const xClumpCollBSPBranchNode& br=tree->branchNodes[cur_idx];
            const int axis=(int)((br.leftInfo & 0xCu)>>2);
            if(bmin[axis]<br.leftValue)
            {
                cur_type=br.leftInfo & 0x3u;
                cur_idx=br.leftInfo>>12;
                if(bmax[axis]>=br.rightValue && sp<40)
                {
                    stack[sp].type=br.rightInfo & 0x3u;
                    stack[sp].index=br.rightInfo>>12;
                    ++sp;
                }
            }
            else
            {
                cur_type=br.rightInfo & 0x3u;
                cur_idx=br.rightInfo>>12;
            }
        }
    }
}

void copy_pose(MatPose& dst,const RwMatrix* m)
{
    dst.right=*(const xVec3*)&m->right;
    dst.up=*(const xVec3*)&m->up;
    dst.at=*(const xVec3*)&m->at;
    dst.pos=*(const xVec3*)&m->pos;
}
bool vec3_match(const xVec3& a,const xVec3& b)
{
    return fabsf(a.x-b.x)<=1e-5f && fabsf(a.y-b.y)<=1e-5f && fabsf(a.z-b.z)<=1e-5f;
}
bool pose_match(const MatPose& a,const RwMatrix* m)
{
    return vec3_match(a.right,*(const xVec3*)&m->right) &&
           vec3_match(a.up,*(const xVec3*)&m->up) &&
           vec3_match(a.at,*(const xVec3*)&m->at) &&
           vec3_match(a.pos,*(const xVec3*)&m->pos);
}

void fill(Patch* p,xShadowSimpleCache* cache,xEnt* caster,float reach)
{
    p->center=*(xVec3*)&caster->model->Mat->pos;
    p->receiver=cache->castOnEnt; p->model=NULL; p->matrix=NULL;
    p->scene=globals.sceneCur->sceneID;
    p->reach=reach; p->height=cache->shadowHeight; p->count=0; p->local_count=0; p->filled=frame;
    p->valid=true; p->has_fill_pose=false; p->clip_valid=false;
    float min_y,max_y;
    height_window(cache->shadowHeight,p->center.y,reach,min_y,max_y);
    RpIntersection query;
    query.type=rpINTERSECTBOX;
    query.t.box.inf.x=p->center.x-reach;
    query.t.box.inf.y=min_y;
    query.t.box.inf.z=p->center.z-reach;
    query.t.box.sup.x=p->center.x+reach;
    query.t.box.sup.y=max_y;
    query.t.box.sup.z=p->center.z+reach;
    const float xz_slack=0.05f;
    Gather gather={p,true,query.t.box.inf.x-xz_slack,query.t.box.sup.x+xz_slack,
                   min_y,max_y,query.t.box.inf.z-xz_slack,query.t.box.sup.z+xz_slack};
    if(p->receiver) {
        bool allow_skinned=false;
        xModelInstance* m=psp_shadow_receiver_model(p->receiver,&allow_skinned);
        // Root-space collision model for animated rideable platforms (or rest-pose
        // visible mesh when the collision proxy has inside-out winding).
        if(m && m->Mat && (allow_skinned || iModelNumBones(m->Data)<=1) && RpAtomicGetFrame(m->Data)) {
            p->model=m->Data; p->matrix=m->Mat;
            copy_pose(p->fill_pose,m->Mat);
            p->has_fill_pose=true;
            RwFrameTransform(RpAtomicGetFrame(m->Data),m->Mat,rwCOMBINEREPLACE);
            RpAtomicForAllIntersections(m->Data,&query,collect_model,&gather);
            p->local_count=p->count;
        } else {
            // Unqueryable receiver (multi-bone platform / AABB-only caster):
            // leave patch empty so caller falls back to the flat quad on
            // cache->shadowHeight instead of projecting onto a JSP floor below.
            ++builds;
            return;
        }
    }
    gather.local=false;
    xEnv* env=globals.sceneCur->env;
    if(env && env->geom && env->geom->jsp && env->geom->jsp->colltree) {
        // Bit 8 explicitly marks shadow receivers, including decorations which
        // do not have bit 4 (player/physics collision). Restore the global mask.
        U8 old=xClumpColl_FilterFlags;
        xClumpColl_FilterFlags=8;
        PSP_SHADOW_SURFACE_TEST_HOOK(env->geom->jsp->colltree);
        gather_world_shadow_tris(
            env->geom->jsp->colltree,p,
            query.t.box.inf.x,query.t.box.inf.y,query.t.box.inf.z,
            query.t.box.sup.x,query.t.box.sup.y,query.t.box.sup.z,
            gather.min_x,gather.max_x,gather.min_z,gather.max_z);
        xClumpColl_FilterFlags=old;
    }
    ++builds;
}
Patch* patch_for(xShadowSimpleCache* cache)
{
    unsigned oldest=0;
    for(unsigned i=0;i<kPatches;++i) {
        if(patch_slots[i].key==cache) return &patches[i];
        if(!patch_slots[i].key) oldest=i;
        else if(patch_slots[oldest].key && frame-patch_slots[i].used>frame-patch_slots[oldest].used) oldest=i;
    }
    Patch* p=&patches[oldest];
    p->key=cache;
    p->receiver=NULL; p->model=NULL; p->matrix=NULL;
    p->scene=0; p->used=0; p->filled=0; p->count=0; p->local_count=0;
    p->clip_start=0; p->clip_count=0; p->clip_gen=0;
    p->reach=0.0f; p->height=0.0f; p->clip_height=0.0f;
    p->valid=false; p->has_fill_pose=false; p->clip_valid=false;
    p->clip_has_receiver=false; p->clip_has_pose=false;
    patch_slots[oldest].key=cache;
    patch_slots[oldest].used=0;
    return p;
}
void span_grow(Span& s,float x,float y,float z)
{
    if(x<s.minx) s.minx=x;
    if(x>s.maxx) s.maxx=x;
    if(y<s.miny) s.miny=y;
    if(y>s.maxy) s.maxy=y;
    if(z<s.minz) s.minz=z;
    if(z>s.maxz) s.maxz=z;
}
void set_vertex(ShadowVertex* v,const PspShadowPoint& p,const xVec3& n,U8 alpha,Span& s)
{
    // Geometry follows the receiver; this lift only separates depth rounding.
    const float px=p.x+n.x*0.004f, py=p.y+n.y*0.004f, pz=p.z+n.z*0.004f;
#ifdef PSP
    v->u=p.u; v->v=p.v;
    v->color=((uint32_t)alpha)<<24;
    v->x=px; v->y=py; v->z=pz;
#else
    RwIm3DVertexSetPos(v,px,py,pz);
    v->u=p.u; v->v=p.v;
    RwIm3DVertexSetRGBA(v,0,0,0,alpha);
#endif
    span_grow(s,px,py,pz);
}
void append(const PspShadowPoint& a,const PspShadowPoint& b,const PspShadowPoint& c,
            const xVec3& normal,U8 alpha,RwRaster* raster)
{
    float area=(b.x-a.x)*(c.z-a.z)-(b.z-a.z)*(c.x-a.x);
    if(fabsf(area)<1e-8f) return;
    if(vertex_count+3>kVertices) { ++batch_overflow; return; }
    if(!span_count || spans[span_count-1].raster!=raster) {
        if(span_count==kSlots) { ++batch_overflow; return; }
        Span& s=spans[span_count++];s.raster=raster;s.start=vertex_count;s.count=0;
        s.minx=s.miny=s.minz=1e38f; s.maxx=s.maxy=s.maxz=-1e38f;
    }
    Span& sp=spans[span_count-1];
    set_vertex(&vertices[vertex_count++],a,normal,alpha,sp);
    set_vertex(&vertices[vertex_count++],b,normal,alpha,sp);
    set_vertex(&vertices[vertex_count++],c,normal,alpha,sp);
    sp.count+=3; ++output_tris;
}
void emit_cached(const ClippedVert* src,unsigned n,U8 alpha,RwRaster* raster)
{
    if(!n) return;
    if(vertex_count+n>kVertices) { ++batch_overflow; return; }
    if(!span_count || spans[span_count-1].raster!=raster) {
        if(span_count==kSlots) { ++batch_overflow; return; }
        Span& s=spans[span_count++];s.raster=raster;s.start=vertex_count;s.count=0;
        s.minx=s.miny=s.minz=1e38f; s.maxx=s.maxy=s.maxz=-1e38f;
    }
    Span& sp=spans[span_count-1];
    ShadowVertex* dst=&vertices[vertex_count];
#ifdef PSP
    const uint32_t col=((uint32_t)alpha)<<24;
    for(unsigned i=0;i<n;++i) {
        const ClippedVert& cv=src[i];
        dst[i].u=cv.u; dst[i].v=cv.v; dst[i].color=col;
        dst[i].x=cv.x; dst[i].y=cv.y; dst[i].z=cv.z;
        span_grow(sp,cv.x,cv.y,cv.z);
    }
#else
    for(unsigned i=0;i<n;++i) {
        dst[i].x=src[i].x; dst[i].y=src[i].y; dst[i].z=src[i].z;
        dst[i].u=src[i].u; dst[i].v=src[i].v;
        dst[i].r=0; dst[i].g=0; dst[i].b=0; dst[i].a=alpha;
        span_grow(sp,src[i].x,src[i].y,src[i].z);
    }
#endif
    vertex_count+=n;
    sp.count+=n;
    output_tris+=n/3;
}
bool corners_match(const xVec3 a[4],const xVec3 b[4],float tol)
{
    for(unsigned i=0;i<4;++i) {
        if(fabsf(a[i].x-b[i].x)>tol || fabsf(a[i].z-b[i].z)>tol) return false;
    }
    return true;
}
}

xModelInstance* psp_shadow_receiver_model(xEnt* ent, bool* out_allow_skinned)
{
    if(out_allow_skinned) *out_allow_skinned=false;
    if(!ent || !ent->model) return NULL;
    xModelInstance* m=ent->model;
    if(ent->collModel && ent->collModel!=m && ent->collModel->Mat==m->Mat && ent->collModel->Data) {
        if(!is_inverted_coll_geometry(ent->collModel->Data->geometry)) {
            return ent->collModel;
        }
        if(out_allow_skinned) *out_allow_skinned=true;
    }
    return m;
}

void psp_shadow_surface_reset()
{
    memset(patches,0,sizeof(patches));
    memset(patch_slots,0,sizeof(patch_slots));
    memset(inverted_coll_cache,0,sizeof(inverted_coll_cache));
    inverted_coll_count=0;
    frame=vertex_count=span_count=clip_pool_used=clip_pool_reset_frame=frame_npc_fills=0;
    ++clip_pool_gen;
    builds=hits=clip_hits=input_tris=output_tris=patch_overflow=batch_overflow=0;
    frame_stats = PspShadowSurfaceFrame();
}
void psp_shadow_surface_begin_frame()
{
    ++frame;
    vertex_count=span_count=frame_npc_fills=0;
    frame_stats = PspShadowSurfaceFrame();
}

void psp_shadow_surface_configure(bool profile, bool bounds)
{
    profile_frame = profile;
    reject_bounds = bounds;
}

PspShadowSurfaceFrame psp_shadow_surface_frame_stats()
{
    return frame_stats;
}

void psp_shadow_surface_add(xShadowSimpleCache* cache,xEnt* caster)
{
    if(!cache->raster || cache->shadowHeight==1e38f) return;
    const xVec3& pos=*(xVec3*)&caster->model->Mat->pos;
    // Distant non-player/non-boulder shadow cull (>18m: ~3-5px in distance/fog).
    // Keep full BSP surface projection for all visible shadows <=18m (no flat quad shortcut
    // that floats or clips through sloped terrain/stairs).
    float caster_d2=0.0f;
    const bool distant_caster=(caster->baseType!=eBaseTypePlayer && caster->baseType!=eBaseTypeBoulder);
    if(distant_caster) {
        const xVec3& eye=*(xVec3*)&globals.camera.mat.pos;
        float cdx=pos.x-eye.x,cdy=pos.y-eye.y,cdz=pos.z-eye.z;
        caster_d2=cdx*cdx+cdy*cdy+cdz*cdz;
        if(caster_d2>=324.0f) return;
    }
    const float clip_tol = distant_caster
        ? (caster_d2 > 144.0f ? 0.060f : (caster_d2 > 100.0f ? 0.050f : (caster_d2 > 64.0f ? 0.020f : 0.004f)))
        : 0.005f;
    const float height_tol = distant_caster
        ? (caster_d2 > 144.0f ? 0.060f : (caster_d2 > 100.0f ? 0.050f : (caster_d2 > 64.0f ? 0.020f : 0.004f)))
        : 0.005f;
    Patch* p=patch_for(cache);
    const float dx=pos.x-p->center.x,dy=pos.y-p->center.y,dz=pos.z-p->center.z;
    bool changed=p->receiver!=cache->castOnEnt || p->scene!=globals.sceneCur->sceneID;
    if(!changed && p->receiver && p->receiver->model) {
        xModelInstance* rm=psp_shadow_receiver_model(p->receiver,NULL);
        if(!rm || p->matrix!=rm->Mat || p->model!=rm->Data) changed=true;
    }
    // Ultra-fast clip-cache hit path for stationary/distant casters/receivers: skips det/reach/1/det math.
    if(p->valid && !changed && p->clip_valid && p->clip_gen==clip_pool_gen &&
       dx*dx+dz*dz<=0.04f && fabsf(dy)<=0.20f &&
       fabsf(cache->shadowHeight-p->height)<=0.25f &&
       fabsf(cache->shadowHeight-p->clip_height)<=height_tol &&
       corners_match(cache->corner,p->clip_corner,clip_tol)) {
        const bool receiver_ok = (!p->receiver && !p->clip_has_receiver) ||
            (p->receiver && p->clip_has_receiver && p->clip_has_pose && p->matrix &&
             p->receiver->model && p->receiver->model->Mat==p->matrix &&
             pose_match(p->clip_pose,p->matrix));
        const bool periodic_due = (p->count==0) ? (frame-p->filled>=30u)
                                                : (p->receiver && (frame-p->filled>=90u));
        if(receiver_ok && !periodic_due) {
            ++hits;
            p->used=frame;
            patch_slots[p-patches].used=frame;
            ++clip_hits;
            emit_cached(&clip_pool[p->clip_start],p->clip_count,cache->alpha,(RwRaster*)cache->raster);
            return;
        }
    }
    const xVec3& origin=cache->corner[0];
    float ux=cache->corner[1].x-origin.x,uz=cache->corner[1].z-origin.z;
    float vx=cache->corner[2].x-origin.x,vz=cache->corner[2].z-origin.z;
    float det=ux*vz-uz*vx;
    if(fabsf(det)<1e-8f) return;
    float reach=0;
    for(unsigned i=0;i<4;++i) {
        float cdx=fabsf(cache->corner[i].x-pos.x),cdz=fabsf(cache->corner[i].z-pos.z);
        if(cdx>reach) reach=cdx;
        if(cdz>reach) reach=cdz;
    }
    bool receiver_moved=false;
    if(p->receiver && p->matrix) {
        if(!p->has_fill_pose || !pose_match(p->fill_pose,p->matrix)) receiver_moved=true;
    }
    bool periodic=false;
    if(p->count==0) periodic=(frame-p->filled>=30u);
    else if(p->receiver) periodic=(frame-p->filled>=(receiver_moved ? 30u : 90u));
    if(!p->valid || changed || reach+0.10f>p->reach ||
       dx*dx+dz*dz>0.04f || fabsf(dy)>0.20f ||
       fabsf(cache->shadowHeight-p->height)>0.25f || periodic) {
        if(distant_caster && frame_npc_fills>=kMaxNpcFillsPerFrame) {
            if(!p->valid || changed) {
                PspShadowPoint q[4];
                for(unsigned i=0;i<4;++i) {
                    q[i].x=cache->corner[i].x;q[i].y=cache->corner[i].y+0.018f;q[i].z=cache->corner[i].z;
                    q[i].u=(i==1 || i==3)?1.0f:0.0f;q[i].v=i>=2?1.0f:0.0f;
                }
                xVec3 up={0,1,0};
                append(q[0],q[1],q[2],up,cache->alpha,(RwRaster*)cache->raster);
                append(q[1],q[2],q[3],up,cache->alpha,(RwRaster*)cache->raster);
                return;
            }
            ++hits;
        } else {
            if(distant_caster) ++frame_npc_fills;
            const uint64_t start = profile_frame ? platform_time_us() : 0;
            fill(p,cache,caster,reach+0.15f);
            if (profile_frame) frame_stats.gather_us += (unsigned)(platform_time_us() - start);
        }
    }
    else ++hits;
    p->used=frame;
    patch_slots[p-patches].used=frame;
    bool clip_receiver_ok=true;
    if(p->clip_valid) {
        if((p->receiver!=NULL)!=p->clip_has_receiver) clip_receiver_ok=false;
        else if(p->receiver && p->clip_has_pose) {
            if(!p->matrix || !p->receiver->model || p->receiver->model->Mat!=p->matrix ||
               !pose_match(p->clip_pose,p->matrix))
                clip_receiver_ok=false;
        } else if(p->receiver && p->matrix!=NULL) {
            clip_receiver_ok=false;
        }
    }
    if(clip_receiver_ok && p->clip_valid && p->clip_gen==clip_pool_gen &&
       fabsf(cache->shadowHeight-p->clip_height)<=height_tol &&
       corners_match(cache->corner,p->clip_corner,clip_tol)) {
        ++clip_hits;
        emit_cached(&clip_pool[p->clip_start],p->clip_count,cache->alpha,(RwRaster*)cache->raster);
        return;
    }
    float min_y,max_y;
    height_window(cache->shadowHeight,pos.y,reach+0.15f,min_y,max_y);
    const float inv_det=1.0f/det;
    const uint64_t clip_start = profile_frame ? platform_time_us() : 0;
    // The U/V transform below clips against the parallelogram defined by
    // corners 0, 1 and 2. Bound that same footprint, including rounding slack.
    float min_x = 0.0f, max_x = 0.0f, min_z = 0.0f, max_z = 0.0f;
    if (reject_bounds)
    {
        min_x = origin.x + fminf(0.0f, ux) + fminf(0.0f, vx) - 0.01f;
        max_x = origin.x + fmaxf(0.0f, ux) + fmaxf(0.0f, vx) + 0.01f;
        min_z = origin.z + fminf(0.0f, uz) + fminf(0.0f, vz) - 0.01f;
        max_z = origin.z + fmaxf(0.0f, uz) + fmaxf(0.0f, vz) + 0.01f;
    }
    unsigned before=vertex_count;
    unsigned prev_overflow=batch_overflow;
    for(unsigned ti=0;ti<p->count;++ti) {
        const SurfaceTri& t=p->tri[ti];
        xVec3 v[3],n=t.normal;
        const bool is_local=(ti<p->local_count);
        if(is_local) {
            if(!p->matrix) continue;
            for(unsigned i=0;i<3;++i) xMat4x3Toworld(&v[i],(xMat4x3*)p->matrix,&t.v[i]);
        } else {
            if(n.y<kMinNormalY) continue;
            for(unsigned i=0;i<3;++i) v[i]=t.v[i];
        }
        float tmin=v[0].y,tmax=v[0].y;
        for(unsigned i=1;i<3;++i) {
            if(v[i].y<tmin) tmin=v[i].y;
            if(v[i].y>tmax) tmax=v[i].y;
        }
        if(tmax<min_y || tmin>max_y) continue;
        if (reject_bounds &&
            ((v[0].x < min_x && v[1].x < min_x && v[2].x < min_x) ||
             (v[0].x > max_x && v[1].x > max_x && v[2].x > max_x) ||
             (v[0].z < min_z && v[1].z < min_z && v[2].z < min_z) ||
             (v[0].z > max_z && v[1].z > max_z && v[2].z > max_z)))
        {
            ++frame_stats.bounds_rejects;
            continue;
        }
        if(is_local) {
            xMat3x3RMulVec(&n,(xMat3x3*)p->matrix,&t.normal);
            const float n2=n.x*n.x+n.y*n.y+n.z*n.z;
            if(n.y<=0.0f || n2<=1e-12f || n.y*n.y<(kMinNormalY*kMinNormalY)*n2) continue;
        }
        PspShadowPoint in[3],out[8];
        float min_u=1e38f,max_u=-1e38f,min_v=1e38f,max_v=-1e38f;
        for(unsigned i=0;i<3;++i) {
            float x=v[i].x-origin.x,z=v[i].z-origin.z;
            float u=(x*vz-z*vx)*inv_det;
            float w=(ux*z-uz*x)*inv_det;
            in[i].x=v[i].x;in[i].y=v[i].y;in[i].z=v[i].z;
            in[i].u=u;in[i].v=w;
            if(u<min_u) min_u=u;
            if(u>max_u) max_u=u;
            if(w<min_v) min_v=w;
            if(w>max_v) max_v=w;
        }
        if(max_u<=0.0f || min_u>=1.0f || max_v<=0.0f || min_v>=1.0f) continue;
        if(is_local) xVec3Normalize(&n,&n);
        if(min_u>=0.0f && max_u<=1.0f && min_v>=0.0f && max_v<=1.0f) {
            if(tmax<=max_y && tmin>=min_y)
                append(in[0],in[1],in[2],n,cache->alpha,(RwRaster*)cache->raster);
            continue;
        }
        int count=psp_shadow_clip_triangle(in,out);
        for(int i=1;i<count-1;++i) {
            const PspShadowPoint& a=out[0];
            const PspShadowPoint& b=out[i];
            const PspShadowPoint& c=out[i+1];
            float cy_min=a.y<b.y ? (a.y<c.y ? a.y : c.y) : (b.y<c.y ? b.y : c.y);
            float cy_max=a.y>b.y ? (a.y>c.y ? a.y : c.y) : (b.y>c.y ? b.y : c.y);
            if(cy_max>max_y || cy_min<min_y) continue;
            append(a,b,c,n,cache->alpha,(RwRaster*)cache->raster);
        }
    }
    if(before==vertex_count && batch_overflow==prev_overflow) {
        // Preserve the original blob for unusual/non-JSP scenes, unqueryable
        // receivers, or steep steps where every candidate triangle fell outside
        // the +/-0.85m vertical window.
        PspShadowPoint q[4];
        for(unsigned i=0;i<4;++i) {
            q[i].x=cache->corner[i].x;q[i].y=cache->corner[i].y+0.018f;q[i].z=cache->corner[i].z;
            q[i].u=(i==1 || i==3)?1.0f:0.0f;q[i].v=i>=2?1.0f:0.0f;
        }
        xVec3 up={0,1,0};
        append(q[0],q[1],q[2],up,cache->alpha,(RwRaster*)cache->raster);
        append(q[1],q[2],q[3],up,cache->alpha,(RwRaster*)cache->raster);
    }
    {
        unsigned emitted=vertex_count-before;
        if(emitted<=kClipPool) {
            bool can_store=true;
            if(clip_pool_used+emitted>kClipPool) {
                if(clip_pool_reset_frame!=frame) {
                    clip_pool_used=0;
                    ++clip_pool_gen;
                    clip_pool_reset_frame=frame;
                } else {
                    can_store=false;
                }
            }
            if(can_store) {
                p->clip_start=clip_pool_used;
                p->clip_count=emitted;
                p->clip_gen=clip_pool_gen;
                p->clip_height=cache->shadowHeight;
                p->clip_has_receiver=(p->receiver!=NULL);
                p->clip_has_pose=(p->receiver && p->matrix!=NULL);
                if(p->clip_has_pose) copy_pose(p->clip_pose,p->matrix);
                for(unsigned i=0;i<4;++i) p->clip_corner[i]=cache->corner[i];
                for(unsigned i=0;i<emitted;++i) {
                    const ShadowVertex& sv=vertices[before+i];
                    ClippedVert& dv=clip_pool[clip_pool_used++];
                    dv.x=sv.x; dv.y=sv.y; dv.z=sv.z; dv.u=sv.u; dv.v=sv.v;
                }
                p->clip_valid=true;
            } else {
                p->clip_valid=false;
            }
        } else {
            p->clip_valid=false;
        }
    }
    if (profile_frame) frame_stats.clip_us += (unsigned)(platform_time_us() - clip_start);
}
void psp_shadow_surface_render()
{
    if(vertex_count) {
        PspShadowRenderScope scope(2u);
        RwRenderStateSet(rwRENDERSTATESRCBLEND,(void*)rwBLENDINVSRCCOLOR);
        RwRenderStateSet(rwRENDERSTATEDESTBLEND,(void*)rwBLENDDESTCOLOR);
        RwRenderStateSet(rwRENDERSTATEVERTEXALPHAENABLE,(void*)TRUE);
        RwRenderStateSet(rwRENDERSTATESHADEMODE,(void*)rwSHADEMODEGOURAUD);
        RwRenderStateSet(rwRENDERSTATETEXTUREADDRESS,(void*)rwTEXTUREADDRESSCLAMP);
        for(unsigned s=0;s<span_count;++s) {
            RwRenderStateSet(rwRENDERSTATETEXTURERASTER,spans[s].raster);
#ifdef PSP
            psp_gu_draw_world_shadow_tris(vertices+spans[s].start, spans[s].count,
                                          spans[s].minx, spans[s].miny, spans[s].minz,
                                          spans[s].maxx, spans[s].maxy, spans[s].maxz);
#else
            for(unsigned off=0;off<spans[s].count;) {
                unsigned n=spans[s].count-off;if(n>1536) n=1536;
                if(RwIm3DTransform(vertices+spans[s].start+off,n,NULL,
                    rwIM3D_VERTEXUV|rwIM3D_VERTEXXYZ|rwIM3D_VERTEXRGBA))
                    RwIm3DRenderPrimitive(rwPRIMTYPETRILIST);
                RwIm3DEnd();off+=n;
            }
#endif
        }
    }
    if(frame==30u || (frame && frame%300u==0u))
        platform_log("ShadowSurface: frame=%u builds=%u hits=%u clip_hits=%u input=%u output=%u patch_overflow=%u batch_overflow=%u",
                     frame,builds,hits,clip_hits,input_tris,output_tris,patch_overflow,batch_overflow);
    vertex_count=span_count=0;
}
