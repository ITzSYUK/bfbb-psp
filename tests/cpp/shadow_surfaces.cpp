static void quad(xShadowSimpleCache& c,float y)
{
 c.raster=1;c.alpha=80;c.shadowHeight=y;
 c.corner[0].x=0.8f;c.corner[0].y=y+0.002f;c.corner[0].z=0;
 c.corner[1].x=0;c.corner[1].y=y+0.002f;c.corner[1].z=0.8f;
 c.corner[2].x=0;c.corner[2].y=y+0.002f;c.corner[2].z=-0.8f;
 c.corner[3].x=-0.8f;c.corner[3].y=y+0.002f;c.corner[3].z=0;
}
int main()
{
 // Clipping must preserve a sloping receiver plane and bounded UVs.
 unsigned random=7;
 for(int k=0;k<10000;++k){
  PspShadowPoint in[3],out[8];
  for(int i=0;i<3;++i){random=random*1664525u+1013904223u;float x=((random>>16)%8000)/1000.0f-4;
   random=random*1664525u+1013904223u;float z=((random>>16)%8000)/1000.0f-4;
   in[i].x=x;in[i].z=z;in[i].y=2+.5f*x-.25f*z;in[i].u=(x+1)*.5f;in[i].v=(z+1)*.5f;}
  int n=psp_shadow_clip_triangle(in,out);assert(n>=0 && n<=8);
  for(int i=0;i<n;++i){assert(out[i].u>=-1e-5f&&out[i].u<=1.00001f&&out[i].v>=-1e-5f&&out[i].v<=1.00001f);
   assert(fabsf(out[i].y-(2+.5f*out[i].x-.25f*out[i].z))<0.00001f);}
 }
 Matrix mat={};mat.right.x=mat.up.y=mat.at.z=1;
 RpAtomic atomic={&mat};Model model={&atomic,&mat};xEnt caster={&model,0};
 xShadowSimpleCache cache={};quad(cache,0);
 world_tri[0].p[0].x=-2;world_tri[0].p[0].z=-2;
 world_tri[0].p[1].x=-2;world_tri[0].p[1].z=2;
 world_tri[0].p[2].x=2;world_tri[0].p[2].z=-2;
 world_tri[0].flags=12;
 world_tri[1]=world_tri[0];world_tri[1].flags=8;
 for(int i=0;i<3;++i)world_tri[1].p[i].y=.12f;
 world_tri[2]=world_tri[0];world_tri[2].flags=4;
 for(int i=0;i<3;++i)world_tri[2].p[i].y=.30f;
 world_count=3;
 psp_shadow_surface_reset();psp_shadow_surface_begin_frame();psp_shadow_surface_add(&cache,&caster);
 assert(world_queries==1 && xClumpColl_FilterFlags==4 && patch_overflow==0);
 bool decoration=false;
 for(unsigned i=0;i<vertex_count;++i){assert(vertices[i].y<.2f);if(vertices[i].y>.123f)decoration=true;}
 assert(decoration); // non-colliding shell receives a shadow on its visible top
 unsigned count_before=vertex_count;
 psp_shadow_surface_add(&cache,&caster);assert(world_queries==1 && hits==1);
 assert(span_count==1 && vertex_count==2*count_before); // same texture batched
 psp_shadow_surface_render();assert(transforms==1 && render_calls==1 && !scope_depth && !vertex_count);
 psp_shadow_surface_begin_frame();psp_shadow_surface_add(&cache,&caster);assert(world_queries==1);
 // Simulated non-planar log cap: peak 3cm above the edge. A single flat quad
 // would be buried here; emitted vertices must follow the actual triangles.
 world_count=0;model_count=4;
 xVec3 ring[4]={{-1,0,-1},{-1,0,1},{1,0,1},{1,0,-1}};
 for(unsigned i=0;i<4;++i){model_tri[i].p[0]=ring[i];model_tri[i].p[1]=ring[(i+1)%4];
  model_tri[i].p[2].x=0;model_tri[i].p[2].y=.03f;model_tri[i].p[2].z=0;}
 xEnt platform={&model,0};cache.castOnEnt=&platform;
 psp_shadow_surface_begin_frame();psp_shadow_surface_add(&cache,&caster);
 assert(model_queries==1 && patch_overflow==0);
 float max_y=0;for(unsigned i=0;i<vertex_count;++i)if(vertices[i].y>max_y)max_y=vertices[i].y;
 assert(max_y>.033f); // projection follows cap peak rather than Y=2mm
 mat.pos.y=.1f;
 psp_shadow_surface_begin_frame();psp_shadow_surface_add(&cache,&caster);
 assert(model_queries==1); // live platform transform, cached local triangles
 max_y=0;for(unsigned i=0;i<vertex_count;++i)if(vertices[i].y>max_y)max_y=vertices[i].y;
 assert(max_y>.133f);
 // A scene change must not dereference a receiver from a freed scene arena.
 Patch* old=patch_for(&cache);old->receiver=(xEnt*)(uintptr_t)0x1234;
 scene.sceneID=2;cache.castOnEnt=0;mat.pos.y=0;
 psp_shadow_surface_begin_frame();psp_shadow_surface_add(&cache,&caster);
 assert(old->scene==2 && !old->receiver);
 int queries_before=world_queries;
 psp_shadow_surface_begin_frame();psp_shadow_surface_add(&cache,&caster);
 assert(world_queries==queries_before); // empty patches are cached too
 // Adversarial density stays within fixed storage, stops early, and reports truncation.
 for(unsigned i=0;i<134;++i)world_tri[i]=world_tri[0];world_count=134;
 unsigned in_before=input_tris;
 scene.sceneID=3;psp_shadow_surface_begin_frame();psp_shadow_surface_add(&cache,&caster);
 assert(patch_overflow==1 && patch_for(&cache)->count==128 && input_tris==in_before+129);
 assert(vertex_count<=kVertices);
 psp_shadow_surface_render();assert(!scope_depth);

 // Standing on a raised bridge/log must NOT duplicate the shadow onto a floor 3m below.
 world_count=1;
 world_tri[0].flags=12;
 for(int i=0;i<3;++i)world_tri[0].p[i].y=0.0f;
 model_count=4;
 for(unsigned i=0;i<4;++i){
  model_tri[i].p[0]=ring[i];model_tri[i].p[1]=ring[(i+1)%4];
  model_tri[i].p[2].x=0;model_tri[i].p[2].y=.03f;model_tri[i].p[2].z=0;
 }
 Matrix bridge_mat={};bridge_mat.right.x=bridge_mat.up.y=bridge_mat.at.z=1;bridge_mat.pos.y=3.0f;
 RpAtomic bridge_atomic={&bridge_mat};Model bridge_model={&bridge_atomic,&bridge_mat};
 xEnt bridge={&bridge_model,0};
 mat.pos.y=3.0f;quad(cache,3.0f);cache.castOnEnt=&bridge;
 scene.sceneID=4;psp_shadow_surface_begin_frame();psp_shadow_surface_add(&cache,&caster);
 assert(vertex_count>0);
 for(unsigned i=0;i<vertex_count;++i)assert(vertices[i].y>2.5f);
 psp_shadow_surface_render();

 // Multi-bone / unqueryable receiver above a nearby JSP floor must fall back to
 // the flat quad at shadowHeight rather than dropping the shadow onto the floor below.
 test_model_bones=4;
 mat.pos.y=0.4f;quad(cache,0.4f);cache.castOnEnt=&bridge;
 scene.sceneID=5;psp_shadow_surface_begin_frame();psp_shadow_surface_add(&cache,&caster);
 assert(vertex_count==6);
 for(unsigned i=0;i<vertex_count;++i)assert(vertices[i].y>0.41f);
 test_model_bones=0;
 psp_shadow_surface_render();assert(!scope_depth);

 // Steep/leaning door or wall behind the player (like MNU3 pineapple door)
 // must NOT receive a ground blob shadow, even if its bottom touches the floor.
 world_count=2;
 world_tri[0].flags=12;
 world_tri[0].p[0].x=-2;world_tri[0].p[0].y=0;world_tri[0].p[0].z=-2;
 world_tri[0].p[1].x=-2;world_tri[0].p[1].y=0;world_tri[0].p[1].z=2;
 world_tri[0].p[2].x=2; world_tri[0].p[2].y=0;world_tri[0].p[2].z=-2;
 // Leaning door face (~76 deg steep, n.y ~= 0.24) rising from y=0 to y=1.6m
 world_tri[1].flags=8;
 world_tri[1].p[0].x=-0.5f;world_tri[1].p[0].y=0.0f; world_tri[1].p[0].z=-0.5f;
 world_tri[1].p[1].x= 0.5f;world_tri[1].p[1].y=0.0f; world_tri[1].p[1].z=-0.5f;
 world_tri[1].p[2].x= 0.0f;world_tri[1].p[2].y=1.6f; world_tri[1].p[2].z=-0.1f;
 mat.pos.y=0.5f;quad(cache,0.0f);cache.castOnEnt=0;
 scene.sceneID=6;psp_shadow_surface_begin_frame();psp_shadow_surface_add(&cache,&caster);
 assert(vertex_count>0);
 for(unsigned i=0;i<vertex_count;++i)assert(vertices[i].y<0.05f);
 // Second stationary frame must reuse the clipped-decal cache and apply updated alpha.
 unsigned prev_clip_hits=clip_hits;
 unsigned prev_vc=vertex_count;
 cache.alpha=42;
 psp_shadow_surface_begin_frame();psp_shadow_surface_add(&cache,&caster);
 assert(clip_hits==prev_clip_hits+1 && vertex_count==prev_vc);
 for(unsigned i=0;i<vertex_count;++i)assert(vertices[i].a==42);
 psp_shadow_surface_render();assert(!scope_depth);

 // Stationary receiver (castOnEnt != NULL) must ALSO reuse clip_pool and avoid 30-frame rebuilds,
 // while immediately invalidating clip_pool when the receiver matrix moves.
 world_count=0;model_count=4;
 for(unsigned i=0;i<4;++i){model_tri[i].p[0]=ring[i];model_tri[i].p[1]=ring[(i+1)%4];
  model_tri[i].p[2].x=0;model_tri[i].p[2].y=.03f;model_tri[i].p[2].z=0;}
 mat.pos.x=0;mat.pos.y=0;mat.pos.z=0;
 quad(cache,0);cache.castOnEnt=&platform;cache.alpha=80;
 scene.sceneID=7;
 psp_shadow_surface_begin_frame();psp_shadow_surface_add(&cache,&caster);
 unsigned b0=builds, ch0=clip_hits, vc_rec=vertex_count;
 psp_shadow_surface_render();
 for(int f=0;f<35;++f) {
  psp_shadow_surface_begin_frame();psp_shadow_surface_add(&cache,&caster);
  assert(vertex_count==vc_rec);
  psp_shadow_surface_render();
 }
 assert(builds==b0 && clip_hits==ch0+35);
 // Move receiver: clip_hits must NOT fire stale cached vertices and Y must follow live matrix.
 mat.pos.y=0.25f;quad(cache,0.25f);
 psp_shadow_surface_begin_frame();psp_shadow_surface_add(&cache,&caster);
 assert(clip_hits==ch0+35);
 float rec_max_y=0;for(unsigned i=0;i<vertex_count;++i)if(vertices[i].y>rec_max_y)rec_max_y=vertices[i].y;
 assert(rec_max_y>0.28f);
 psp_shadow_surface_render();assert(!scope_depth);

 // An off-footprint surface gathered by the broad query may be skipped
 // without changing the decal vertices or UVs of overlapping triangles.
 world_count=2;
 world_tri[1]=world_tri[0];
 for (unsigned i=0;i<3;++i) world_tri[1].p[i].x+=6.0f;
 mat.pos.y=0.2f;quad(cache,0);cache.castOnEnt=0;
 psp_shadow_surface_configure(true,false);
 ++scene.sceneID;
 psp_shadow_surface_begin_frame();psp_shadow_surface_add(&cache,&caster);
 assert(vertex_count>0 && vertex_count<=24);
 RwIm3DVertex original[24];
 const unsigned original_count=vertex_count;
 memcpy(original,vertices,original_count*sizeof(*original));
 psp_shadow_surface_configure(true,true);
 ++scene.sceneID;
 psp_shadow_surface_begin_frame();psp_shadow_surface_add(&cache,&caster);
 assert(vertex_count==original_count && memcmp(original,vertices,original_count*sizeof(*original))==0);
 PspShadowSurfaceFrame profile=psp_shadow_surface_frame_stats();
 assert(profile.bounds_rejects==1 && profile.gather_us>0 && profile.clip_us>0);

 // Mid-range non-player shadows (<=18m) keep full BSP surface projection (no flat quad
 // shortcut that clips/floats on sloped terrain), far non-player shadows (>=18m) are culled,
 // while player shadows at any distance still receive full surface projection.
 mat.pos.x=12.0f;mat.pos.y=0.2f;mat.pos.z=0.0f;
 quad(cache,0);cache.castOnEnt=0;
 int wq_before=world_queries;
 ++scene.sceneID;
 psp_shadow_surface_begin_frame();psp_shadow_surface_add(&cache,&caster);
 assert(world_queries==wq_before+1 && vertex_count>0);
 psp_shadow_surface_render();
 mat.pos.x=19.0f;
 psp_shadow_surface_begin_frame();psp_shadow_surface_add(&cache,&caster);
 assert(world_queries==wq_before+1 && vertex_count==0);
 psp_shadow_surface_render();
 caster.baseType=eBaseTypePlayer;
 psp_shadow_surface_begin_frame();psp_shadow_surface_add(&cache,&caster);
 assert(world_queries==wq_before+2);
 psp_shadow_surface_render();

 // Player clip_tol=0.005m reuses clip_pool under sub-pixel jitter (0.003m) and refreshes on 0.02m move.
 {
  world_count=1;
  world_tri[0].flags=12;
  world_tri[0].p[0].x=-2;world_tri[0].p[0].y=0;world_tri[0].p[0].z=-2;
  world_tri[0].p[1].x=-2;world_tri[0].p[1].y=0;world_tri[0].p[1].z=2;
  world_tri[0].p[2].x= 2;world_tri[0].p[2].y=0;world_tri[0].p[2].z=-2;
  mat.pos.x=0.0f;mat.pos.y=0.2f;mat.pos.z=0.0f;
  quad(cache,0);cache.castOnEnt=0;
  caster.baseType=eBaseTypePlayer;
  ++scene.sceneID;
  psp_shadow_surface_begin_frame();psp_shadow_surface_add(&cache,&caster);
  unsigned pch=clip_hits;
  psp_shadow_surface_render();
  for(int i=0;i<4;++i)cache.corner[i].x+=0.003f;
  psp_shadow_surface_begin_frame();psp_shadow_surface_add(&cache,&caster);
  assert(clip_hits==pch+1);
  psp_shadow_surface_render();
  for(int i=0;i<4;++i)cache.corner[i].x+=0.020f;
  psp_shadow_surface_begin_frame();psp_shadow_surface_add(&cache,&caster);
  assert(clip_hits==pch+1);
  psp_shadow_surface_render();
 }

 // Distant (>12m, <18m) non-player casters use softer 0.04m clip_tol to reuse clip_pool under minor jitter.
 caster.baseType=0;
 world_count=1;
 world_tri[0].flags=12;
 world_tri[0].p[0].x=13;world_tri[0].p[0].y=0;world_tri[0].p[0].z=-2;
 world_tri[0].p[1].x=13;world_tri[0].p[1].y=0;world_tri[0].p[1].z=2;
 world_tri[0].p[2].x=17;world_tri[0].p[2].y=0;world_tri[0].p[2].z=-2;
 mat.pos.x=15.0f;mat.pos.y=0.2f;mat.pos.z=0.0f;
 quad(cache,0);for(int i=0;i<4;++i)cache.corner[i].x+=15.0f;
 cache.castOnEnt=0;
 ++scene.sceneID;
 psp_shadow_surface_begin_frame();psp_shadow_surface_add(&cache,&caster);
 unsigned far_ch=clip_hits;
 psp_shadow_surface_render();
 for(int i=0;i<4;++i)cache.corner[i].x+=0.03f;
 psp_shadow_surface_begin_frame();psp_shadow_surface_add(&cache,&caster);
 assert(clip_hits==far_ch+1);
 psp_shadow_surface_render();

 // SM01-style dense double-layer floor: 125 decorative (flags==8) + 16 collidable (flags==12) = 141 tris
 // must prioritize collidable triangles, cap decorative duplicates at kMaxDecorTris (48), and keep patch_overflow == 0.
 {
  unsigned po_before=patch_overflow;
  world_count=141;
  for(unsigned i=0;i<125;++i) {
   world_tri[i].flags=8;
   world_tri[i].p[0].x=-2;world_tri[i].p[0].y=0.05f;world_tri[i].p[0].z=-2;
   world_tri[i].p[1].x=-2;world_tri[i].p[1].y=0.05f;world_tri[i].p[1].z= 2;
   world_tri[i].p[2].x= 2;world_tri[i].p[2].y=0.05f;world_tri[i].p[2].z=-2;
  }
  for(unsigned i=125;i<141;++i) {
   world_tri[i].flags=12;
   world_tri[i].p[0].x=-2;world_tri[i].p[0].y=0.0f;world_tri[i].p[0].z=-2;
   world_tri[i].p[1].x=-2;world_tri[i].p[1].y=0.0f;world_tri[i].p[1].z= 2;
   world_tri[i].p[2].x= 2;world_tri[i].p[2].y=0.0f;world_tri[i].p[2].z=-2;
  }
  mat.pos.x=0;mat.pos.y=0.2f;mat.pos.z=0;
  quad(cache,0);cache.castOnEnt=0;
  caster.baseType=0;
  ++scene.sceneID;
  psp_shadow_surface_begin_frame();psp_shadow_surface_add(&cache,&caster);
  assert(patch_overflow==po_before);
  assert(patch_for(&cache)->count==64u); // 48 decor + 16 collidable
  psp_shadow_surface_render();
 }

 // Per-frame non-player fill() cap (2/frame): 3 simultaneous new NPCs trigger only 2 fills on frame 1
 // (3rd gets safe flat quad) and the 3rd fills on frame 2; player fill on the same frame is exempt.
 {
  world_count=1;
  world_tri[0].flags=12;
  world_tri[0].p[0].x=-2;world_tri[0].p[0].y=0;world_tri[0].p[0].z=-2;
  world_tri[0].p[1].x=-2;world_tri[0].p[1].y=0;world_tri[0].p[1].z= 2;
  world_tri[0].p[2].x= 2;world_tri[0].p[2].y=0;world_tri[0].p[2].z=-2;
  mat.pos.x=0;mat.pos.y=0.2f;mat.pos.z=0;
  xShadowSimpleCache npc_c[3]={};
  for(int i=0;i<3;++i) quad(npc_c[i],0);
  xShadowSimpleCache pl_c={};quad(pl_c,0);
  xEnt pl_ent={&model,0,eBaseTypePlayer};
  caster.baseType=0;
  ++scene.sceneID;
  unsigned b_start=builds;
  psp_shadow_surface_begin_frame();
  for(int i=0;i<3;++i) psp_shadow_surface_add(&npc_c[i],&caster);
  assert(builds==b_start+2u && vertex_count>0);
  psp_shadow_surface_add(&pl_c,&pl_ent); // player exempt from NPC fill cap
  assert(builds==b_start+3u);
  psp_shadow_surface_render();
  // Frame 2: 3rd NPC now gets its BSP fill.
  psp_shadow_surface_begin_frame();
  for(int i=0;i<3;++i) psp_shadow_surface_add(&npc_c[i],&caster);
  assert(builds==b_start+4u);
  psp_shadow_surface_render();
 }

 // Inside-out collision proxy (KF01-KF05 kelp_leaf_bouncer_coll: negative signed volume,
 // upward-facing bottom cap at Y=0.166 below downward-facing top at Y=0.65) must be skipped
 // in favor of ent->model even when ent->model is multi-bone skinned.
 {
  RwV3d box_v[8]={
   {-1,0.166f,-1}, {1,0.166f,-1}, {1,0.166f,1}, {-1,0.166f,1},
   {-1,0.650f,-1}, {1,0.650f,-1}, {1,0.650f,1}, {-1,0.650f,1}
  };
  // Inside-out box: bottom (0..3) faces +Y, top (4..7) faces -Y, sides face inward.
  RpTriangle inv_t[12]={
   {{0,3,2},0}, {{0,2,1},0},
   {{4,5,6},0}, {{4,6,7},0},
   {{0,1,5},0}, {{0,5,4},0},
   {{1,2,6},0}, {{1,6,5},0},
   {{2,3,7},0}, {{2,7,6},0},
   {{3,0,4},0}, {{3,4,7},0}
  };
  // Outward-facing box: bottom faces -Y, top faces +Y, sides face outward.
  RpTriangle ok_t[12]={
   {{0,2,3},0}, {{0,1,2},0},
   {{4,6,5},0}, {{4,7,6},0},
   {{0,5,1},0}, {{0,4,5},0},
   {{1,6,2},0}, {{1,5,6},0},
   {{2,7,3},0}, {{2,6,7},0},
   {{3,4,0},0}, {{3,7,4},0}
  };
  RpMorphTarget mt={box_v};
  RpGeometry inv_geom={inv_t,12,8,&mt};
  RpGeometry ok_geom={ok_t,12,8,&mt};
  RpAtomic vis_atomic={0,&ok_geom};
  RpAtomic inv_coll_atomic={0,&inv_geom};
  RpAtomic ok_coll_atomic={0,&ok_geom};
  Matrix leaf_mat={{1,0,0},{0,1,0},{0,0,1},{0,0,0}};
  xModelInstance vis_m={&vis_atomic,&leaf_mat};
  xModelInstance inv_coll_m={&inv_coll_atomic,&leaf_mat};
  xModelInstance ok_coll_m={&ok_coll_atomic,&leaf_mat};
  xEnt bad_leaf={&vis_m,&inv_coll_m,0};
  xEnt ok_plat={&vis_m,&ok_coll_m,0};
  bool allow_skinned=false;
  assert(psp_shadow_receiver_model(&bad_leaf,&allow_skinned)==&vis_m);
  assert(allow_skinned);
  assert(psp_shadow_receiver_model(&ok_plat,&allow_skinned)==&ok_coll_m);
  assert(!allow_skinned);

  // Even when vis_m is multi-bone (test_model_bones=7), surface projection must
  // query vis_atomic directly rather than falling back to flat quad or inv_coll_atomic.
  test_model_bones=7;
  model_count=1;
  model_tri[0].flags=12;
  model_tri[0].p[0].x=-1;model_tri[0].p[0].y=0.60f;model_tri[0].p[0].z=-1;
  model_tri[0].p[1].x=-1;model_tri[0].p[1].y=0.60f;model_tri[0].p[1].z= 1;
  model_tri[0].p[2].x= 1;model_tri[0].p[2].y=0.60f;model_tri[0].p[2].z=-1;
  world_count=0;
  mat.pos.x=0;mat.pos.y=2.0f;mat.pos.z=0;
  xShadowSimpleCache leaf_c={};quad(leaf_c,0.60f);leaf_c.castOnEnt=&bad_leaf;
  xEnt pl_ent={&model,0,eBaseTypePlayer};
  last_queried_atomic=0;
  ++scene.sceneID;
  psp_shadow_surface_begin_frame();psp_shadow_surface_add(&leaf_c,&pl_ent);
  assert(last_queried_atomic==&vis_atomic);
  assert(patch_for(&leaf_c)->local_count==1u);
  psp_shadow_surface_render();
  test_model_bones=0;
 }

 puts("surfaces passed");
}
