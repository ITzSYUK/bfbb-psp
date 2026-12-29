#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <stdint.h>
#include "psp_shadow_clip.h"
#include "psp_clump_collide.h"
struct PspShadowSurfaceFrame { unsigned gather_us, clip_us, bounds_rejects; };
static uint64_t platform_time_us() { static uint64_t counter; return ++counter; }
typedef unsigned U32;typedef unsigned char U8;typedef float F32;
struct xVec3 { float x,y,z; };
typedef xVec3 RwV3d;
struct Matrix { xVec3 right,up,at,pos; };
typedef Matrix xMat4x3;typedef Matrix xMat3x3;typedef Matrix RwMatrix;
struct RpTriangle { unsigned short vertIndex[3]; unsigned short matIndex; };
struct RpMorphTarget { RwV3d* verts; };
struct RpGeometry { RpTriangle* triangles; int numTriangles; int numVertices; RpMorphTarget* morphTarget; };
struct RpAtomic { Matrix* mat; RpGeometry* geometry; };
struct xModelInstance { RpAtomic* Data; Matrix* Mat; };
typedef xModelInstance Model;
enum { eBaseTypePlayer = 0x16, eBaseTypeBoulder = 0x37 };
struct xEnt { Model* model; Model* collModel; U8 baseType; };
struct xShadowSimpleCache {
    unsigned raster;float shadowHeight;xVec3 corner[4];xEnt* castOnEnt;U8 alpha;
};
struct RpIntersection { int type; struct { struct {xVec3 inf,sup;} box; } t; };
struct RpWorldSector {};
struct RpCollisionTriangle { xVec3 normal; xVec3* vertices[3]; };
struct RwRaster {};
struct RwIm3DVertex {float x,y,z,u,v;U8 r,g,b,a;};
enum {rpINTERSECTBOX,rwCOMBINEREPLACE,rwRENDERSTATESRCBLEND,
 rwRENDERSTATEDESTBLEND,rwRENDERSTATEVERTEXALPHAENABLE,rwRENDERSTATESHADEMODE,
 rwRENDERSTATETEXTUREADDRESS,rwRENDERSTATETEXTURERASTER,
 rwBLENDINVSRCCOLOR,rwBLENDDESTCOLOR,rwSHADEMODEGOURAUD,rwTEXTUREADDRESSCLAMP,
 rwIM3D_VERTEXUV=1,rwIM3D_VERTEXXYZ=2,rwIM3D_VERTEXRGBA=4,rwPRIMTYPETRILIST=9};
#define TRUE 1
struct xClumpCollBSPBranchNode {
    U32 leftInfo, rightInfo;
    F32 leftValue, rightValue;
};
struct xClumpCollBSPTriangle {
    union { xVec3* p; } v;
    U8 flags, platData;
    unsigned short matIndex;
};
struct xClumpCollBSPTree {
    U32 numBranchNodes;
    xClumpCollBSPBranchNode* branchNodes;
    U32 numTriangles;
    xClumpCollBSPTriangle* triangles;
};
typedef xClumpCollBSPTree Tree;
xClumpCollBSPTree tree={0,0,0,0};
struct Jsp { Tree* colltree; } jsp={&tree};
struct Geom { Jsp* jsp; } geom={&jsp};
struct xEnv { Geom* geom; } env={&geom};
struct Scene { unsigned sceneID; xEnv* env; } scene={1,&env};
struct Camera { Matrix mat; };
struct { Scene* sceneCur; Camera camera; } globals={&scene, {}};
U8 xClumpColl_FilterFlags=4;
int world_queries,model_queries,transforms,render_calls;unsigned last_count,scope_depth;
class PspShadowRenderScope {
public: explicit PspShadowRenderScope(unsigned d) { assert(d==2);++scope_depth; }
 ~PspShadowRenderScope(){--scope_depth;}
};
void RwIm3DVertexSetPos(RwIm3DVertex* v,float x,float y,float z){v->x=x;v->y=y;v->z=z;}
void RwIm3DVertexSetRGBA(RwIm3DVertex* v,U8 r,U8 g,U8 b,U8 a){v->r=r;v->g=g;v->b=b;v->a=a;}
void RwRenderStateSet(int,void*){}
bool RwIm3DTransform(RwIm3DVertex* v,unsigned n,void*,int){
 assert(scope_depth==1 && n<=1536 && n%3==0);++transforms;last_count=n;
 for(unsigned i=0;i<n;++i){assert(v[i].u>=-1e-5f && v[i].u<=1.00001f);assert(v[i].v>=-1e-5f && v[i].v<=1.00001f);}
 return true;
}
void RwIm3DRenderPrimitive(int p){assert(p==rwPRIMTYPETRILIST);++render_calls;}
void RwIm3DEnd(){}
extern "C" void platform_log(const char*,...){}
void xMat4x3Toworld(xVec3* o,xMat4x3* m,const xVec3* v){
 o->x=m->pos.x+m->right.x*v->x+m->up.x*v->y+m->at.x*v->z;
 o->y=m->pos.y+m->right.y*v->x+m->up.y*v->y+m->at.y*v->z;
 o->z=m->pos.z+m->right.z*v->x+m->up.z*v->y+m->at.z*v->z;
}
void xMat3x3RMulVec(xVec3* o,xMat3x3* m,const xVec3* v){Matrix n=*m;n.pos.x=n.pos.y=n.pos.z=0;xMat4x3Toworld(o,&n,v);}
void xVec3Normalize(xVec3* o,const xVec3* v){float r=1/sqrtf(v->x*v->x+v->y*v->y+v->z*v->z);o->x=v->x*r;o->y=v->y*r;o->z=v->z*r;}
unsigned test_model_bones=0;
RpAtomic* last_queried_atomic=0;
unsigned iModelNumBones(RpAtomic*){return test_model_bones;}
RpAtomic* RpAtomicGetFrame(RpAtomic* a){return a;}
void RwFrameTransform(RpAtomic* a,Matrix* m,int){a->mat=m;}
struct Tri { xVec3 p[3];unsigned flags; } world_tri[144],model_tri[8];
unsigned world_count,model_count;
xClumpCollBSPTriangle world_bsp_tris[144];
static void sync_world_bsp(xClumpCollBSPTree* t) {
    ++world_queries;
    assert(xClumpColl_FilterFlags==8);
    t->numBranchNodes=0;
    t->branchNodes=0;
    t->numTriangles=world_count;
    t->triangles=world_count ? world_bsp_tris : 0;
    for(unsigned i=0;i<world_count;++i) {
        world_bsp_tris[i].v.p=world_tri[i].p;
        world_bsp_tris[i].flags=(U8)((world_tri[i].flags & ~1u) | (i+1u<world_count ? 1u : 0u));
        world_bsp_tris[i].platData=0;
        world_bsp_tris[i].matIndex=0;
    }
}
#define PSP_SHADOW_SURFACE_TEST_HOOK(t) sync_world_bsp(t)
RpCollisionTriangle collision(Tri& t){
 RpCollisionTriangle c;for(int i=0;i<3;++i)c.vertices[i]=&t.p[i];
 xVec3 a={t.p[1].x-t.p[0].x,t.p[1].y-t.p[0].y,t.p[1].z-t.p[0].z};
 xVec3 b={t.p[2].x-t.p[0].x,t.p[2].y-t.p[0].y,t.p[2].z-t.p[0].z};
 c.normal.x=a.y*b.z-a.z*b.y;c.normal.y=a.z*b.x-a.x*b.z;c.normal.z=a.x*b.y-a.y*b.x;
 xVec3Normalize(&c.normal,&c.normal);return c;
}
void xClumpColl_ForAllIntersections(Tree*,RpIntersection* q,
 RpCollisionTriangle*(*cb)(RpIntersection*,RpWorldSector*,RpCollisionTriangle*,F32,void*),void* data){
 ++world_queries;assert(xClumpColl_FilterFlags==8);
 for(unsigned i=0;i<world_count;++i)if(world_tri[i].flags&xClumpColl_FilterFlags){RpCollisionTriangle c=collision(world_tri[i]);cb(q,0,&c,0,data);}
}
void RpAtomicForAllIntersections(RpAtomic* a,RpIntersection* q,
 RpCollisionTriangle*(*cb)(RpIntersection*,RpCollisionTriangle*,F32,void*),void* data){
 last_queried_atomic=a;
 ++model_queries;for(unsigned i=0;i<model_count;++i){RpCollisionTriangle c=collision(model_tri[i]);cb(q,&c,0,data);}
}
