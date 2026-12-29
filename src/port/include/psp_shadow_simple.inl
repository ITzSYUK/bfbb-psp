// Included in the staged xShadowSimple.cpp, retaining its tested ray callbacks,
// corner generation and texture batching. No second projection system.
void xShadowSimple_Add(xShadowSimpleCache* cache,xEnt* ent,F32 radius,F32 ecc)
{
    if (!cache || !ent || !ent->model || !ent->model->Mat) return;
    float fade=psp_shadow_fade(cache,ent);
    if (fade<=0.0f) return;
    bool outside=false;
    xVec3 vertices[3];
    xVec3 normal;
    const xVec3& pos=*(xVec3*)&ent->model->Mat->pos;
    if (!(cache->flags&4) && cache->shadowHeight!=1e38f)
    {
        xEnt* receiver=cache->castOnEnt;
        if (receiver && (!receiver->model || !receiver->model->Mat ||
                         !(receiver->baseFlags&0x10) || !xEntIsVisible(receiver)))
        {
            // Destroyed/hidden platforms must not leave a floating cached quad.
            outside=true;
        }
        else
        {
            if (receiver) {
                for (int i=0;i<3;++i)
                    xMat4x3Toworld(&vertices[i],(xMat4x3*)receiver->model->Mat,&cache->poly.vert[i]);
                xMat3x3RMulVec(&normal,(xMat3x3*)receiver->model->Mat,&cache->poly.norm);
                xVec3Normalize(&normal,&normal);
            } else {
                for (int i=0;i<3;++i) vertices[i]=cache->poly.vert[i];
                normal=cache->poly.norm;
            }
            if (normal.y<0.0871557f) outside=true;
            else {
                cache->dydx=-normal.x/normal.y;
                cache->dydz=-normal.z/normal.y;
                // Match edge cross signs against the triangle's 2D signed area so CW faces
                // (e.g. synthesized Tiki quad tris in xShadowSimple.cpp) do not fail outside.
                float tri_sign=(vertices[0].z-vertices[1].z)*(vertices[2].x-vertices[0].x)+
                               (vertices[1].x-vertices[0].x)*(vertices[2].z-vertices[0].z);
                if (fabsf(tri_sign)<=1e-8f) outside=true;
                else {
                    float sgn=(tri_sign>0.0f) ? -1.0f : 1.0f;
                    for (int i=0;i<3;++i) {
                        const xVec3& a=vertices[i];
                        const xVec3& b=vertices[(i+1)%3];
                        float side=((a.z-b.z)*(pos.x-a.x)+(b.x-a.x)*(pos.z-a.z))*sgn;
                        if (side>1e-5f) outside=true;
                    }
                }
                cache->shadowHeight=vertices[0].y+cache->dydx*(pos.x-vertices[0].x)+
                                    cache->dydz*(pos.z-vertices[0].z);
            }
        }
    }
    if (psp_shadow_refresh_simple(cache,ent,outside))
    {
        U16 shadowWas=ent->baseFlags&0x10;
        ent->baseFlags&=(U16)~0x10;
        const F32 shadowDepth=(ent->baseType==eBaseTypePlayer) ? 15.0f : 10.0f;
        xShadowSimple_SceneCollide(cache,(xVec3*)&ent->model->Mat->pos,shadowDepth);
        ent->baseFlags|=shadowWas;
        cache->flags&=(U16)~4;
        cache->pos=pos;
        cache->at=*(xVec3*)&ent->model->Mat->at;
        psp_shadow_sync_receiver(cache);
        outside=false;
    }
    // Never extrapolate a stale receiver plane across a ledge when budgeted out.
    if (outside || cache->shadowHeight==1e38f) return;
    U8 alpha=cache->alpha;
    cache->alpha=(U8)(alpha*fade+0.5f);
    xShadowSimple_CalcCorners(cache,ent,radius,ecc);
    psp_shadow_surface_add(cache,ent);
    cache->alpha=alpha;
}
