#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <stdarg.h>
typedef float F32;
typedef unsigned U32;
typedef int S32;
typedef unsigned short U16;
typedef unsigned char U8;
struct xVec3 { float x,y,z; };
struct xMat4x3 { xVec3 right,up,at,pos; };
typedef xMat4x3 RwMatrix;
typedef xMat4x3 RwMatrixTag;
typedef xMat4x3 xMat3x3;
struct RwSphere { xVec3 center; float radius; };
struct RwPlane { xVec3 normal; float distance; };
struct RwCamera { struct { RwPlane plane; } frustumPlanes[6]; } camera;
struct RpAtomic { RwSphere worldBoundingSphere; };
struct RwRaster { int id; } raster;
struct Model { RwMatrix* Mat; };
struct xShadowSimpleCache {
    U16 flags; U8 alpha; xVec3 pos,at;
    struct xEnt* castOnEnt;
    struct { xVec3 vert[3],norm; } poly;
    float shadowHeight,dydx,dydz;
};
struct xEnt { int baseType; U16 baseFlags; Model* model; bool visible; };
struct xShadowCache { int id; };
enum {eBaseTypePlayer=1,eBaseTypeBoulder=2,eBaseTypeNPC=3,eBaseTypePickup=4};
struct { struct { xMat4x3 mat; } camera; } globals;
bool xEntIsVisible(xEnt* e) { return e->visible; }
typedef int RwRenderState;
enum {
    rwRENDERSTATETEXTURERASTER, rwRENDERSTATETEXTUREADDRESS,
    rwRENDERSTATETEXTUREFILTER, rwRENDERSTATEZTESTENABLE,
    rwRENDERSTATEZWRITEENABLE, rwRENDERSTATECULLMODE,
    rwRENDERSTATEVERTEXALPHAENABLE, rwRENDERSTATESRCBLEND,
    rwRENDERSTATEDESTBLEND, rwRENDERSTATESHADEMODE, rwRENDERSTATEFOGENABLE,
    rwCULLMODECULLNONE=99
};
void* render_states[11];
unsigned depth_offset=7;
void RwRenderStateGet(int state,void* out) { *(void**)out=render_states[state]; }
void RwRenderStateSet(int state,void* value) { render_states[state]=value; }
unsigned psp_gu_shadow_depth_offset(unsigned d) { unsigned old=depth_offset;depth_offset=d;return old; }
int crowd_mode_flag=0;
int psp_gu_is_crowd_mode(void) { return crowd_mode_flag; }
extern "C" void platform_log(const char*,...) {}
int draws,fills,collisions,verts;
float matrix_x;
bool opaque_finished;
void psp_shadow_project_now(RwRaster*, F32,xMat4x3* m,F32,F32,xShadowCache*,S32 fill,xEnt*) {
    assert(opaque_finished);
    assert(render_states[rwRENDERSTATEZTESTENABLE]==(void*)1);
    assert(!render_states[rwRENDERSTATEZWRITEENABLE]);
    assert(render_states[rwRENDERSTATECULLMODE]==(void*)rwCULLMODECULLNONE);
    assert(depth_offset==1);
    ++draws;fills+=fill;matrix_x=m->pos.x;
    for (int i=0;i<11;++i) render_states[i]=0; // exercise full scope restoration
}
int model_out=1;
S32 iModelCull(RpAtomic*,RwMatrix*) { return model_out; }
RwCamera* RwCameraGetCurrentCamera() { return &camera; }
void xMat4x3Toworld(xVec3* out,xMat4x3* m,const xVec3* v) {
    out->x=m->pos.x+m->right.x*v->x+m->up.x*v->y+m->at.x*v->z;
    out->y=m->pos.y+m->right.y*v->x+m->up.y*v->y+m->at.y*v->z;
    out->z=m->pos.z+m->right.z*v->x+m->up.z*v->y+m->at.z*v->z;
}
void xMat3x3RMulVec(xVec3* out,xMat3x3* m,const xVec3* v) {
    xMat4x3 copy=*m;copy.pos.x=copy.pos.y=copy.pos.z=0;xMat4x3Toworld(out,&copy,v);
}
void xVec3Normalize(xVec3* out,const xVec3* in) {
    float r=1/sqrtf(in->x*in->x+in->y*in->y+in->z*in->z);
    out->x=in->x*r;out->y=in->y*r;out->z=in->z*r;
}
void xShadowSimple_SceneCollide(xShadowSimpleCache* c,xVec3*,float) {
    ++collisions;c->shadowHeight=0;c->castOnEnt=0;
    c->poly.vert[0].x=-1;c->poly.vert[0].y=0;c->poly.vert[0].z=-1;
    c->poly.vert[1].x=-1;c->poly.vert[1].y=0;c->poly.vert[1].z=1;
    c->poly.vert[2].x=1;c->poly.vert[2].y=0;c->poly.vert[2].z=-1;
    c->poly.norm.x=0;c->poly.norm.y=1;c->poly.norm.z=0;
}
void xShadowSimple_CalcCorners(xShadowSimpleCache*,xEnt*,float,float) {}
void xShadowSimple_AddVerts(xShadowSimpleCache*) { ++verts; }
void psp_shadow_surface_reset() {}
void psp_shadow_surface_begin_frame() {}
void psp_shadow_surface_add(xShadowSimpleCache* cache,xEnt*) { xShadowSimple_AddVerts(cache); }
