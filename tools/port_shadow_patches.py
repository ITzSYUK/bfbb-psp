"""PSP-only shadow adaptation; upstream engine and asset layouts stay read-only."""


def replace_function(text, signature, replacement):
    start = text.index(signature)
    brace = text.index("{", start)
    depth, end = 1, brace + 1
    while depth:
        depth += (text[end] == "{") - (text[end] == "}")
        end += 1
    return text[:start] + replacement + text[end:]


def patch_shadows(rel, text):
    targets = {
        "src/SB/Game/zScene.cpp", "src/SB/Game/zNPCSupplement.cpp",
        "src/SB/Game/zNPCTypeVillager.cpp", "src/SB/Core/x/xShadowSimple.cpp",
        "src/SB/Core/x/xShadow.cpp",
    }
    if rel not in targets or '#include "psp_shadow.h"' in text:
        return text
    text = '#include "psp_shadow.h"\n' + text.replace("\r\n", "\n")
    if rel.endswith("/zScene.cpp"):
        text = text.replace("    zScene* s = globals.sceneCur;\n\n    globals.currWorld",
                            "    zScene* s = globals.sceneCur;\n    psp_shadow_begin_frame();\n\n    globals.currWorld", 1)
        text = text.replace("    xShadowSimple_Render();", "    psp_shadow_flush();\n    xShadowSimple_Render();", 1)
    elif rel.endswith("/zNPCSupplement.cpp"):
        text = text.replace("void NPCC_RenderProjTexture(RwRaster*", "void psp_shadow_project_now(RwRaster*", 1)
        text = text.replace("static void NPCC_ShadowCacheReset()\n{",
                            "static void NPCC_ShadowCacheReset()\n{\n    psp_shadow_reset();", 1)
        text = text.replace("void NPCC_ShadowCacheRelease(xShadowCache* shadcache)\n{",
                            "void NPCC_ShadowCacheRelease(xShadowCache* shadcache)\n{\n    psp_shadow_forget(shadcache);", 1)
        text = text.replace("    if (da_cache != NULL)\n    {",
                            "    if (da_cache != NULL)\n    {\n        psp_shadow_cache_reserved(da_cache);", 1)
    elif rel.endswith("/zNPCTypeVillager.cpp"):
        start = text.index("        static S32 takeThePain = 0;")
        end = text.index("        if (shadCache)", start)
        text = text[:start] + """        // Reserve/release with a dead band; alpha is already zero at 30m.
        needit = 0;
        if (ds2_cam < SQ(30.0f) && !shadCache)
        {
            shadCache = NPCC_ShadowCacheReserve();
            needit = 1;
        }
        else if (ds2_cam > SQ(32.0f) && shadCache)
        {
            NPCC_ShadowCacheRelease(shadCache);
            shadCache = NULL;
        }

""" + text[end:]
        text = text.replace("    S32 fillit;\n", "", 1)
        text = text.replace("            F32 ratio = CLAMP(ds2_cam / SQ(30.0f), 0.0f, 1.0f);\n"
                            "            F32 alpha = CLAMP(1.0f - ratio + 0.3f, 0.0f, 1.0f);\n"
                            "            fillit = alpha;",
                            "            F32 alpha = CLAMP((SQ(30.0f) - ds2_cam) / (SQ(30.0f) - SQ(25.0f)), 0.0f, 1.0f);", 1)
    elif rel.endswith("/xShadowSimple.cpp"):
        text = text.replace("void xShadowSimple_Init()\n{", "void xShadowSimple_Init()\n{\n    psp_shadow_reset();", 1)
        text = replace_function(text, "void xShadowSimple_Add(", '#include "psp_shadow_simple.inl"')
        text = replace_function(text, "void xShadowSimple_Render()", "void xShadowSimple_Render()\n{\n    psp_shadow_surface_render();\n}")
        text = text.replace("        xClumpColl_ForAllIntersections(env->geom->jsp->colltree, &isx, shadowRayCB, cache);",
                            "        unsigned char previous_filter = xClumpColl_FilterFlags;\n"
                            "        xClumpColl_FilterFlags |= 8;\n"
                            "        xClumpColl_ForAllIntersections(env->geom->jsp->colltree, &isx, shadowRayCB, cache);\n"
                            "        xClumpColl_FilterFlags = previous_filter;", 1)
        # A small physical lift plus one reversed-Z depth unit in the scoped GU
        # pass. Large world-space offsets cannot fix distant quantization safely.
        text = text.replace("0.02f + (cache->shadowHeight", "0.002f + (cache->shadowHeight")
        text = text.replace("        cache->dydx = -tempnorm.x / tempnorm.y;",
                            "        if (tempnorm.y < 0.0871557f) { cache->shadowHeight = 1e38f; return; }\n"
                            "        cache->dydx = -tempnorm.x / tempnorm.y;", 1)
    elif rel.endswith("/xShadow.cpp"):
        # Offscreen shadow-map caches are disabled on PSP, so replace the dead
        # qsort/sCacheList[6] loops and skip distant non-player/boulder casters
        # (>=26m, matching psp_shadow_fade release threshold) before iModelCullPlusShadow.
        mgr_body = """void xShadowManager_Render()
{
    S32 i;
    U8 old_xClumpColl_FilterFlags;

    old_xClumpColl_FilterFlags = xClumpColl_FilterFlags;
    xClumpColl_FilterFlags |= 0x20;

    i = 0;
    while (i < sMgrCount)
    {
        xEnt* ent = sMgrList[i].ent;
        if (!ent || !ent->model || !xEntIsVisible(ent) || (ent->model->Flags & 0x400))
        {
            sMgrList[i] = sMgrList[sMgrCount - 1];
            sMgrCount--;
        }
        else
        {
            i++;
        }
    }

    const xVec3& eye = globals.camera.mat.pos;
    for (i = 0; i < sMgrCount; i++)
    {
        xEnt* ent = sMgrList[i].ent;
        if (!ent->simpShadow || !ent->model || !ent->model->Mat)
        {
            continue;
        }

        // Skip shadows for ground-moving robots (marked in zNPCRobot::Reset via 0x8000u)
        // while keeping shadows for airborne/jumping/falling robots (|vel.y| > 0.25),
        // flying robots, bosses, villagers, Tikis, boulders, and the player.
        if ((ent->simpShadow->flags & 0x8000u) &&
            (!ent->frame || (ent->frame->vel.y >= -0.25f && ent->frame->vel.y <= 0.25f)))
        {
            continue;
        }

        const RwV3d& pos = ent->model->Mat->pos;
        if (ent->baseType != eBaseTypePlayer && ent->baseType != eBaseTypeBoulder)
        {
            const F32 dx = eye.x - pos.x;
            const F32 dy = eye.y - pos.y;
            const F32 dz = eye.z - pos.z;
            if (dx * dx + dy * dy + dz * dz >= 676.0f)
            {
                continue;
            }
        }

        S32 shadowOutside;
        xVec3 shadVec;
        shadVec.x = pos.x;
        shadVec.y = pos.y - ((ent->baseType == eBaseTypePlayer) ? 15.0f : 10.0f);
        shadVec.z = pos.z;

        iModelCullPlusShadow(ent->model->Data, ent->model->Mat, &shadVec, &shadowOutside);

        if (shadowOutside != 0)
        {
            continue;
        }

        F32 rad;
        if (ent->baseType == eBaseTypeBoulder)
        {
            rad = ent->model->Data->boundingSphere.radius;
            if (rad > 0.75f)
            {
                rad = 0.75f;
            }
            rad *= 2.0f;
        }
        else if (ent->bound.type == XBOUND_TYPE_SPHERE)
        {
            rad = ent->bound.sph.r;
        }
        else
        {
            rad = 0.167f *
                  (ent->bound.box.box.upper.x + ent->bound.box.box.upper.y +
                   ent->bound.box.box.upper.z - ent->bound.box.box.lower.x -
                   ent->bound.box.box.lower.y - ent->bound.box.box.lower.z);
        }

        if (ent->simpShadow) xShadowSimple_Add(ent->simpShadow, ent, rad, 1.0f);
    }

    xClumpColl_FilterFlags = old_xClumpColl_FilterFlags;
}"""
        text = replace_function(text, "void xShadowManager_Render()", mgr_body)
        # Each receiver previously forced ZWRITE back on. Projection now runs
        # inside an explicit scope; keep it off between receiver submissions.
        start = text.index("void xShadowReceiveShadow(")
        end = text.index("static void xShadowReceiveShadowFastPS2", start)
        block = text[start:end].replace("rwRENDERSTATEZWRITEENABLE, (void*)1", "rwRENDERSTATEZWRITEENABLE, (void*)0")
        text = text[:start] + block + text[end:]
    return text
