
static void near(float a,float b){assert(fabsf(a-b)<0.00002f);}
int main(){
 iParMgrInit();
 RwFrame frame; xMat4x3Identity(&frame.ltm);RwCamera camera={&frame};globals.camera.lo_cam=&camera;
 RwRaster raster;RwTexture texture={&raster};xParSysAsset asset={1};zParSys sys={&asset,&texture};
 xPar p;memset(&p,0,sizeof(p));p.m_pos.x=10;p.m_pos.y=20;p.m_pos.z=30;p.m_size=2;
 p.m_c[0]=255;p.m_c[1]=80;p.m_c[2]=16;p.m_c[3]=190;p.m_vel.z=2;
 xParCmdTex tex={0.1f,0.2f,0.9f,0.8f,0.2f,0.3f};p.m_texIdx[0]=2;p.m_texIdx[1]=1;
 xParGroup group={&p,&tex};
 // PS2 VU scalar oracle: corners = pivoted centre +/- half camera R/U.
 const unsigned flags[]={1,8,32,16,64,8|16,32|64};
 for(unsigned f=0;f<sizeof(flags)/sizeof(*flags);++f){
  asset.parFlags=flags[f];submitted.clear();xPar saved=p;
  iParMgrRenderParSys_Sprite(&sys,&group);assert(submitted.size()==6 && bound==&raster);
  assert(memcmp(&saved,&p,sizeof(p))==0);
  float dx=(flags[f]&8)?-1:(flags[f]&32)?1:0;
  float dy=(flags[f]&16)?-1:(flags[f]&64)?1:0;
  near(submitted[0].x,11+dx);near(submitted[0].y,21+dy);near(submitted[0].z,30);
  near(submitted[1].x,9+dx);near(submitted[1].y,19+dy);
  near(submitted[2].x,9+dx);near(submitted[2].y,21+dy);
  near(submitted[0].u,0.5f);near(submitted[0].v,0.5f);
  near(submitted[1].u,0.7f);near(submitted[1].v,0.8f);
  assert(submitted[0].r==255 && submitted[0].g==80 && submitted[0].a==190);
 }
 asset.parFlags=1;group.m_cmdTex=0;sys.txtr_particle=0;submitted.clear();
 iParMgrRenderParSys_Sprite(&sys,&group);assert(bound==0);near(submitted[0].u,0);near(submitted[1].v,1);
 // Camera LTM, rather than a fixed world plane or the frame's stale local transform.
 frame.ltm.right.x=0;frame.ltm.right.z=1;submitted.clear();iParMgrRenderParSys_Sprite(&sys,&group);
 near(submitted[0].x,10);near(submitted[0].z,31);xMat4x3Identity(&frame.ltm);
 // PS2 has opposite signed lengths for Streak and InvStreak (GC did not).
 submitted.clear();iParMgrRenderParSys_Streak(&sys,&group);assert(submitted.size()==3);
 near(submitted[0].z,30);near(submitted[1].z,20);near(submitted[2].z,20);
 near(submitted[0].u,0.5f);near(submitted[0].v,1);
 submitted.clear();iParMgrRenderParSys_InvStreak(&sys,&group);near(submitted[1].z,40);
 submitted.clear();iParMgrRenderParSys_QuadStreak(&sys,&group);assert(submitted.size()==6);
 near(submitted[0].z,30);near(submitted[1].z,20);near(submitted[5].u,1);near(submitted[5].v,1);
 submitted.clear();iParMgrRenderParSys_Ground(&sys,&group);assert(submitted.size()==6);
 near(submitted[0].x,9);near(submitted[0].y,20);near(submitted[0].z,29);
 near(submitted[1].x,11);near(submitted[1].z,31);
 submitted.clear();iParMgrRenderParSys_Flat(&sys,&group);assert(submitted.size()==6);
 near(submitted[0].x,9);near(submitted[0].z,29);near(submitted[1].x,11);near(submitted[1].z,29);
 // Empty groups and multiple buffer boundaries; every input triangle survives.
 typedef void (*Render)(void*,xParGroup*);
 Render render[]={iParMgrRenderParSys_Sprite,iParMgrRenderParSys_Streak,iParMgrRenderParSys_InvStreak,
                  iParMgrRenderParSys_QuadStreak,iParMgrRenderParSys_Ground,iParMgrRenderParSys_Flat};
 std::vector<xPar> many(503,p);
 for(unsigned i=0;i<many.size();++i)many[i].m_next=i+1<many.size()?&many[i+1]:0;
 for(unsigned r=0;r<6;++r){
  submitted.clear();group.m_root=0;render[r](&sys,&group);assert(submitted.empty());
  group.m_root=&many[0];render[r](&sys,&group);assert(submitted.size()==many.size()*(r==1||r==2?3:6));
  assert(gRenderBuffer.m_indexCount==0 && gRenderBuffer.m_vertexCount==0);
 }
 globals.camera.lo_cam=0;group.m_root=&p;submitted.clear();iParMgrRenderParSys_Sprite(&sys,&group);assert(submitted.size()==6);
 // An invalid index must not read beyond the supplied vertex array.
 submitted.clear();RwIm3DVertex vertices[3];memset(vertices,0,sizeof(vertices));U16 indices[]={0,1,2,0,1,99};
 iRenderTrianglesImmediate(0,sizeof(vertices[0]),vertices,3,indices,6);assert(submitted.size()==3);
}
