#pragma once
#include <assert.h>
#include <math.h>
#include <string.h>
#include <vector>
typedef int S32; typedef float F32; typedef unsigned U32;
typedef unsigned char U8; typedef unsigned short U16;
struct xVec3 {
 float x,y,z;
 xVec3 operator-() const {xVec3 v={-x,-y,-z};return v;}
 xVec3 operator+(const xVec3& b)const{xVec3 v={x+b.x,y+b.y,z+b.z};return v;}
 xVec3 operator-(const xVec3& b)const{xVec3 v={x-b.x,y-b.y,z-b.z};return v;}
 xVec3 operator*(float s)const{xVec3 v={x*s,y*s,z*s};return v;}
 void operator+=(const xVec3& b){*this=*this+b;}
 void operator-=(const xVec3& b){*this=*this-b;}
 void operator=(float s){x=y=z=s;}
};
struct xVec4 {float x,y,z,w;};
struct xMat3x3 {xVec3 right;unsigned flags;xVec3 up;unsigned p1;xVec3 at;unsigned p2;};
struct xMat4x3:xMat3x3 {xVec3 pos;unsigned p3;};
inline void xMat4x3Identity(xMat4x3* m){memset(m,0,sizeof(*m));m->right.x=m->up.y=m->at.z=1;}
inline void xVec3Inv(xVec3* a,const xVec3* b){*a=-*b;}
inline void xMat3x3Euler(xMat3x3* m,float yaw,float pitch,float roll){
 float cy=cosf(yaw),sy=sinf(yaw),cp=cosf(pitch),sp=sinf(pitch),cr=cosf(roll),sr=sinf(roll);
 m->right.x=cy*cr+sy*sp*sr;m->right.y=cp*sr;m->right.z=-sy*cr+cy*sp*sr;
 m->up.x=-cy*sr+sy*sp*cr;m->up.y=cp*cr;m->up.z=sy*sr+cy*sp*cr;
 m->at.x=sy*cp;m->at.y=-sp;m->at.z=cy*cp;
}
struct RxObjSpace3DVertex {float x,y,z,nx,ny,nz;U8 r,g,b,a;float u,v;};
typedef RxObjSpace3DVertex RwIm3DVertex;
inline void RwIm3DVertexSetPos(RwIm3DVertex* v,float x,float y,float z){v->x=x;v->y=y;v->z=z;}
inline void RwIm3DVertexSetRGBA(RwIm3DVertex* v,U8 r,U8 g,U8 b,U8 a){v->r=r;v->g=g;v->b=b;v->a=a;}
struct RwRaster {}; struct RwTexture {RwRaster* raster;};
struct RwFrame {xMat4x3 ltm;};struct RwCamera {RwFrame* frame;};
inline RwFrame* RwCameraGetFrame(RwCamera* c){return c->frame;}
inline xMat4x3* RwFrameGetLTM(RwFrame* f){return &f->ltm;}
struct Globals {struct {RwCamera* lo_cam;} camera;};static Globals globals;
struct xPar {xPar* m_next;U8 m_c[4];xVec3 m_pos;float m_size;xVec3 m_vel;U8 m_texIdx[2];U8 m_rotdeg[3];};
struct xParCmdTex {float x1,y1,x2,y2,unit_width,unit_height;};
struct xParGroup {xPar* m_root;xParCmdTex* m_cmdTex;};
struct xParSysAsset {U8 parFlags;};struct zParSys {xParSysAsset* tasset;RwTexture* txtr_particle;};
struct tagiRenderArrays {U16 m_index[960];RxObjSpace3DVertex m_vertex[480];float m_vertexTZ[480];};
struct tagiRenderInput {U16* m_index;RxObjSpace3DVertex* m_vertex;float* m_vertexTZ;U32 m_mode;
 S32 m_vertexType,m_vertexTypeSize,m_indexCount,m_vertexCount;xMat4x3 m_camViewMatrix;xVec4 m_camViewR,m_camViewU;};
enum {rwIM3D_VERTEXUV=1,rwPRIMTYPETRILIST=3,rwRENDERSTATETEXTURERASTER=1};
static std::vector<RwIm3DVertex> submitted;static RwRaster* bound;
static RwIm3DVertex* pending;static int pending_count;
inline void RwRenderStateSet(int state,void* p){assert(state==rwRENDERSTATETEXTURERASTER);bound=(RwRaster*)p;}
inline void* RwIm3DTransform(RwIm3DVertex* v,int n,void*,int flags){
 assert(n>0 && n<=1536 && n%3==0 && flags==rwIM3D_VERTEXUV);pending=v;pending_count=n;return v;
}
inline void RwIm3DRenderPrimitive(int prim){assert(prim==rwPRIMTYPETRILIST);submitted.insert(submitted.end(),pending,pending+pending_count);}
inline void RwIm3DEnd(){pending=0;pending_count=0;}
void iRenderInit();void iRenderFlush();void iRenderSetCameraViewMatrix(xMat4x3*);
