#include "psp_bubble_bounce.h"
#include "psp_model_render2d.h"
#include "rw_psp_internal.h"
#include "zFX.h"
extern "C" {
#include "platform.h"
}

namespace {
bool enabled = true;
bool profile;
unsigned callbacks, passes, fallbacks;
uint64_t cpu_us;
struct BounceTimer {
    uint64_t start;
    BounceTimer() : start(profile ? platform_time_us() : 0) {}
    ~BounceTimer() { if (profile) cpu_us += platform_time_us() - start; }
};
struct MaterialState {
    PspMaterialWrap* material;
    RwRGBA color;
    RpMatFXMaterialFlags effects;
    RwTexture* env;
    RwReal coeff;
};
}

void psp_bubble_bounce_enable(bool value) { enabled = value; }
void psp_bubble_bounce_profile(bool value) { profile = value; }
void psp_bubble_bounce_report() {
    platform_log("BubbleBounce: callbacks=%u passes=%u fallback=%u cpu_us=%u profile=%d enabled=%d",
        callbacks, passes, fallbacks, (unsigned)cpu_us, profile, enabled);
}

RpAtomic* psp_bubble_bounce_render(RpAtomic* atomic, const xFXBubbleParams* params)
{
    if (!atomic || !atomic->geometry) return atomic;
    const BounceTimer timer;
    ++callbacks;
    // Keep custom/tweaked pass configurations and unusual assets on the original path.
    if (!enabled || !atomic || !atomic->geometry || !params || !params->pass3 ||
        params->pass1_alpha != 0 || params->pass2_alpha != 0 ||
        !gAtomicRenderCallBack || atomic->geometry->matList.numMaterials > 32)
    {
        ++fallbacks;
        if (params) passes += params->pass1 + params->pass2 + params->pass3;
        return xFXBubbleRender(atomic);
    }

    RpGeometry* geom = atomic->geometry;
    MaterialState saved[32];
    const RwUInt32 flags = geom->flags;
    const RwUInt32 surface_flags = gFXSurfaceFlags;
    void* cull = NULL;
    void* valpha = NULL;
    RwRenderStateGet(rwRENDERSTATECULLMODE, &cull);
    RwRenderStateGet(rwRENDERSTATEVERTEXALPHAENABLE, &valpha);
    for (int i = 0; i < geom->matList.numMaterials; ++i)
    {
        PspMaterialWrap* m = (PspMaterialWrap*)geom->matList.materials[i];
        saved[i].material = m;
        if (!m) continue;
        saved[i].color = m->mat.color;
        saved[i].effects = m->matfx_flags;
        saved[i].env = m->env_tex;
        saved[i].coeff = m->env_coeff;
    }
    RwRenderStateSet(rwRENDERSTATECULLMODE, (void*)rwCULLMODECULLBACK);
    if (params->pass3_alpha < 255)
        RwRenderStateSet(rwRENDERSTATEVERTEXALPHAENABLE, (void*)1);
    geom->flags |= rpGEOMETRYMODULATEMATERIALCOLOR;
    // Avoid iModelSetMaterialAlpha's shared reset bookkeeping: the caller may
    // already have a pending tint/alpha restore for this atomic. Clear any
    // outer instance alpha override so pass3_alpha is honored by PSP GU.
    psp_gu_clear_instance_alpha_mod();
    for (int i = 0; i < geom->matList.numMaterials; ++i)
        if (saved[i].material) saved[i].material->mat.color.alpha = params->pass3_alpha;
    AtomicDisableMatFX(atomic);
    gFXSurfaceFlags = 0x10;
    xFXAtomicEnvMapSetup(atomic, params->env_map, params->env_map_coeff);
    gFXSurfaceFlags = surface_flags;
    // ZTEST/ZWRITE are inherited. This PSP backend always uses alpha-test > 0,
    // so the discarded alpha=0 passes write neither color nor Z. The original
    // platform's masked depth pass is not the behavior implemented by PSP GU.
    // iDrawSetFBMSK is a no-op on this PSP backend; do not introduce a GU mask.
    (*gAtomicRenderCallBack)(atomic);
    ++passes;
    for (int i = 0; i < geom->matList.numMaterials; ++i)
    {
        PspMaterialWrap* m = saved[i].material;
        if (!m) continue;
        m->mat.color = saved[i].color;
        m->matfx_flags = saved[i].effects;
        m->env_tex = saved[i].env;
        m->env_coeff = saved[i].coeff;
    }
    geom->flags = flags;
    gFXSurfaceFlags = surface_flags;
    if (params->pass3_alpha < 255)
        RwRenderStateSet(rwRENDERSTATEVERTEXALPHAENABLE, valpha);
    RwRenderStateSet(rwRENDERSTATECULLMODE, cull);
    static bool reported = false;
    if (!reported) {
        platform_log("BubbleBounce: one-pass active alpha=%u inherited Z, materials restored", params->pass3_alpha);
        reported = true;
    }
    return atomic;
}
