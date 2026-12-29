#ifndef PSP_SHADOW_H
#define PSP_SHADOW_H

#include <rwcore.h>
struct xVec3;
struct xEnt;
struct xModelInstance;
struct xShadowCache;
struct xShadowSimpleCache;

// No engine layouts are extended. All storage is bounded and scene-local.
void psp_shadow_reset();
void psp_shadow_begin_frame();
void psp_shadow_flush();
void psp_shadow_forget(xShadowCache* cache);
void psp_shadow_cache_reserved(xShadowCache* cache);
float psp_shadow_fade(xShadowSimpleCache* cache, xEnt* ent);
bool psp_shadow_refresh_simple(xShadowSimpleCache* cache, xEnt* ent, bool outside);
void psp_shadow_sync_receiver(xShadowSimpleCache* cache);
xModelInstance* psp_shadow_receiver_model(xEnt* ent, bool* out_allow_skinned = NULL);
void psp_shadow_surface_reset();
void psp_shadow_surface_begin_frame();
void psp_shadow_surface_add(xShadowSimpleCache* cache, xEnt* ent);
void psp_shadow_surface_render();
struct PspShadowSurfaceFrame
{
    unsigned gather_us, clip_us, bounds_rejects;
};
void psp_shadow_surface_configure(bool profile, bool reject_bounds);
PspShadowSurfaceFrame psp_shadow_surface_frame_stats();

class PspShadowRenderScope
{
    void* saved[11];
    unsigned int previous_depth;
public:
    explicit PspShadowRenderScope(unsigned int depth_offset=1u);
    ~PspShadowRenderScope();
private:
    PspShadowRenderScope(const PspShadowRenderScope&);
    PspShadowRenderScope& operator=(const PspShadowRenderScope&);
};
#endif
