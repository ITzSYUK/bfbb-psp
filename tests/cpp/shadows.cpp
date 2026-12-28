int main()
{
    xMat4x3 mat={};mat.right.x=mat.up.y=mat.at.z=1;
    Model model={&mat};xEnt npc={eBaseTypeNPC,0x10,&model,true};
    void* original[11];
    for (int i=0;i<11;++i) original[i]=render_states[i]=(void*)(size_t)(i+11);
    psp_shadow_reset();psp_shadow_begin_frame();
    xShadowCache cache={1};
    psp_shadow_cache_reserved(&cache);
    NPCC_RenderProjTexture(&raster,1,&mat,1,10,&cache,0,&npc);
    assert(draws==0);
    mat.pos.x=99;opaque_finished=true;psp_shadow_flush();
    assert(draws==1 && fills==1 && matrix_x==0); // copied stack matrix
    assert(depth_offset==7 && memcmp(original,render_states,sizeof(original))==0);
    mat.pos.x=0;
    psp_shadow_begin_frame();NPCC_RenderProjTexture(&raster,1,&mat,1,10,&cache,0,&npc);
    NPCC_RenderProjTexture(&raster,1,&mat,1,10,&cache,0,&npc);psp_shadow_flush();
    assert(draws==2 && fills==1); // deduplicated, stationary patch reused
    mat.pos.x=0.11f;psp_shadow_begin_frame();
    NPCC_RenderProjTexture(&raster,1,&mat,1,10,&cache,0,&npc);psp_shadow_flush();
    assert(fills==2);
    psp_shadow_begin_frame();NPCC_RenderProjTexture(&raster,1,&mat,1,10,&cache,0,&npc);
    psp_shadow_forget(&cache);psp_shadow_flush();assert(draws==3);
    // Same pool address after release must refill; no queued pointer survives.
    psp_shadow_cache_reserved(&cache);
    NPCC_RenderProjTexture(&raster,1,&mat,1,10,&cache,0,&npc);assert(fills==3 && draws==4);
    psp_shadow_reset();psp_shadow_begin_frame();
    xShadowCache many[33];
    for(int i=0;i<33;++i)NPCC_RenderProjTexture(&raster,1,&mat,1,10,&many[i],0,&npc);
    assert(count==32 && overflows==1);psp_shadow_flush();
    assert(memcmp(original,render_states,sizeof(original))==0 && depth_offset==7);
    psp_shadow_reset();psp_shadow_begin_frame();
    { xShadowCache stack_cache;
      NPCC_RenderProjTexture(&raster,1,&mat,1,10,&stack_cache,1,&npc);
      NPCC_RenderProjTexture(&raster,1,&mat,1,10,&stack_cache,1,&npc);
    }
    assert(count==2 && !queue[0].cache && !queue[1].cache);
    psp_shadow_flush(); // distinct transient calls survive without stack pointers

    psp_shadow_reset();
    xShadowSimpleCache blob={};blob.flags=4;blob.alpha=80;
    mat.pos.x=16.0f;
    float f=psp_shadow_fade(&blob,&npc);assert(f>0 && f<1);
    mat.pos.x=18.0f;assert(psp_shadow_fade(&blob,&npc)==0);
    mat.pos.x=19.1f;assert(psp_shadow_fade(&blob,&npc)==0);
    mat.pos.x=18.5f;assert(psp_shadow_fade(&blob,&npc)==0);
    mat.pos.x=17.9f;assert(psp_shadow_fade(&blob,&npc)>0);
    // Pickup shadow fades at 6..8m (release 9m)
    xEnt pickup={eBaseTypePickup,0x10,&model,true};
    xShadowSimpleCache pk_blob={};pk_blob.flags=4;
    mat.pos.x=7.0f;float pf=psp_shadow_fade(&pk_blob,&pickup);assert(pf>0 && pf<1);
    mat.pos.x=8.0f;assert(psp_shadow_fade(&pk_blob,&pickup)==0);
    mat.pos.x=5.9f;assert(psp_shadow_fade(&pk_blob,&pickup)==1.0f);
    // Crowd-mode NPC shadow fades at 10..13m (release 14m)
    crowd_mode_flag=1;
    xShadowSimpleCache cr_blob={};cr_blob.flags=4;
    mat.pos.x=11.5f;float cf=psp_shadow_fade(&cr_blob,&npc);assert(cf>0 && cf<1);
    mat.pos.x=13.0f;assert(psp_shadow_fade(&cr_blob,&npc)==0);
    mat.pos.x=9.9f;assert(psp_shadow_fade(&cr_blob,&npc)==1.0f);
    crowd_mode_flag=0;
    mat.pos.x=0;
    psp_shadow_begin_frame();xShadowSimple_Add(&blob,&npc,1,1);
    assert(collisions==1 && verts==1 && blob.alpha==80 && npc.baseFlags==0x10);
    for(int i=0;i<20;++i){psp_shadow_begin_frame();xShadowSimple_Add(&blob,&npc,1,1);}
    assert(collisions==1 && verts==21); // stationary caster: no blind two-per-frame rays
    mat.pos.x=1;psp_shadow_begin_frame();xShadowSimple_Add(&blob,&npc,1,1);
    assert(collisions==2); // left the cached triangle: immediate query
    mat.pos.x=0;
    xEnt platform={0,0x10,&model,false};blob.castOnEnt=&platform;
    psp_shadow_begin_frame();xShadowSimple_Add(&blob,&npc,1,1);
    assert(collisions==3 && !blob.castOnEnt); // removed receiver
    platform.visible=true;blob.castOnEnt=&platform;
    psp_shadow_begin_frame();xShadowSimple_Add(&blob,&npc,1,1);
    assert(blob.shadowHeight==0); // live platform plane remains finite
    psp_shadow_reset();psp_shadow_begin_frame();
    xShadowSimpleCache budgets[12]={};
    for(int i=0;i<12;++i){budgets[i].shadowHeight=1e38f;budgets[i].pos.x=1;}
    unsigned queried=0;
    for(int i=0;i<12;++i)queried+=psp_shadow_refresh_simple(&budgets[i],&npc,false);
    assert(queried==0);
    unsigned observed=0;
    for(int f=0;f<3;++f) {
        psp_shadow_begin_frame();queried=0;
        for(int i=0;i<12;++i) if(psp_shadow_refresh_simple(&budgets[i],&npc,false)) {
            assert(!(observed&(1u<<i)));observed|=1u<<i;++queried;
            budgets[i].pos=mat.pos;budgets[i].shadowHeight=0;
        }
        assert(queried==4);
    }
    assert(observed==0xfffu); // fair even when walked in the same order
    npc.baseType=eBaseTypePlayer;
    budgets[11].pos.x=1;
    assert(psp_shadow_refresh_simple(&budgets[11],&npc,false));
    mat.pos.x=100;assert(psp_shadow_fade(&blob,&npc)==1); // player exempt

    // Top-plane caster rejection must preserve a visible downward shadow.
    RpAtomic atomic={};atomic.worldBoundingSphere.center.y=12;atomic.worldBoundingSphere.radius=1;
    for(int i=0;i<6;++i)camera.frustumPlanes[i].plane.distance=1000;
    camera.frustumPlanes[0].plane.normal.y=1;camera.frustumPlanes[0].plane.distance=10;
    xVec3 foot={0,2,0};int outside=-1;
    assert(iModelCullPlusShadow(&atomic,&mat,&foot,&outside)==1 && outside==0);
    foot.y=13;assert(iModelCullPlusShadow(&atomic,&mat,&foot,&outside)==1 && outside==1);
    model_out=0;assert(iModelCullPlusShadow(&atomic,&mat,&foot,&outside)==0 && outside==0);
    model_out=1;camera.frustumPlanes[0].plane.distance=1000;
    // A renderer occluder reject is not evidence that the whole shadow is hidden.
    assert(iModelCullPlusShadow(&atomic,&mat,&foot,&outside)==1 && outside==0);

    // Stationary CW receiver triangle (like synthesized Tiki tops in xShadowSimple.cpp)
    // must NOT trigger outside=true or 4-frame raycast storms; moving receiver refreshes within 4 frames.
    psp_shadow_reset();
    xShadowSimpleCache tiki_blob={};tiki_blob.flags=0;tiki_blob.alpha=80;
    xMat4x3 tiki_mat={};tiki_mat.right.x=tiki_mat.up.y=tiki_mat.at.z=1;
    xEnt tiki_ent={eBaseTypeNPC,0x10,&model,true};
    Model tiki_model={&tiki_mat};tiki_ent.model=&tiki_model;
    mat.pos.x=0;mat.pos.y=0.5f;mat.pos.z=0;
    tiki_blob.shadowHeight=0.0f;tiki_blob.castOnEnt=&tiki_ent;
    tiki_blob.poly.vert[0].x=0.25f;tiki_blob.poly.vert[0].y=0.0f;tiki_blob.poly.vert[0].z=0.0f;
    tiki_blob.poly.vert[1].x=-0.25f;tiki_blob.poly.vert[1].y=0.0f;tiki_blob.poly.vert[1].z=0.25f;
    tiki_blob.poly.vert[2].x=-0.25f;tiki_blob.poly.vert[2].y=0.0f;tiki_blob.poly.vert[2].z=-0.25f;
    tiki_blob.poly.norm.x=0;tiki_blob.poly.norm.y=1;tiki_blob.poly.norm.z=0;
    tiki_blob.pos=mat.pos;
    psp_shadow_sync_receiver(&tiki_blob);
    int base_coll=collisions;
    for(int f=0;f<30;++f){psp_shadow_begin_frame();xShadowSimple_Add(&tiki_blob,&npc,0.667f,1.0f);}
    assert(collisions==base_coll); // stationary CW receiver: zero raycasts for 30 frames
    tiki_mat.pos.y=0.2f; // receiver moved -> must refresh after 4 frames without waiting 90
    for(int f=0;f<5;++f){psp_shadow_begin_frame();xShadowSimple_Add(&tiki_blob,&npc,0.667f,1.0f);}
    assert(collisions==base_coll+1);

    // Crowded simultaneous outside=true edge crossings cap immediate NPC raycasts at 2/frame
    // while player and first-time casters remain exempt and deferred NPCs queue fairly.
    psp_shadow_reset();
    xEnt crowd_npc={eBaseTypeNPC,0x10,&model,true};
    xShadowSimpleCache crowd[5]={};
    for(int i=0;i<5;++i){crowd[i].shadowHeight=0.0f;crowd[i].pos=mat.pos;}
    psp_shadow_begin_frame();
    unsigned immediate_out=0;
    for(int i=0;i<5;++i) immediate_out+=psp_shadow_refresh_simple(&crowd[i],&crowd_npc,true);
    assert(immediate_out==2u);
    // Player is exempt even after the 2 NPC outside slots are used.
    xEnt player_ent={eBaseTypePlayer,0x10,&model,true};
    xShadowSimpleCache pblob={};pblob.shadowHeight=0.0f;pblob.pos=mat.pos;
    assert(psp_shadow_refresh_simple(&pblob,&player_ent,true));
    // Next frame: the 3 deferred NPCs are selected by the fair 4/frame scheduler.
    psp_shadow_begin_frame();
    unsigned next_out=0;
    for(int i=2;i<5;++i) next_out+=psp_shadow_refresh_simple(&crowd[i],&crowd_npc,true);
    assert(next_out==3u);

    puts("shadows passed");
}
