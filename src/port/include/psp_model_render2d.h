#ifndef BFBB_PSP_MODEL_RENDER2D_H
#define BFBB_PSP_MODEL_RENDER2D_H

struct RpAtomic;
struct RwMatrixTag;

#ifdef __cplusplus
extern "C" {
#endif

float psp_gu_active_near_z(void);
float psp_gu_active_draw_distance_radial(void);
void psp_imodel_render_2d(RpAtomic* model, RwMatrixTag* mat, int pre_cls);
int psp_imodel_try_skip_opaque_mat(RpAtomic* model);
int psp_imodel_has_tex_override(void);
void psp_gu_set_instance_mod(float rm, float gm, float bm, unsigned char alpha, int has_rgb, int has_alpha);
void psp_gu_clear_instance_mod(void);
void psp_gu_clear_instance_alpha_mod(void);
void psp_gu_clear_instance_rgb_mod(void);
void psp_imodel_render_pre_cls(RpAtomic* model, RwMatrixTag* mat, int pre_cls);
void psp_imodel_render_bucket(RpAtomic* model, const RpAtomic* orig_model, RwMatrixTag* mat);
int psp_imodel_last_cull_pre_cls(void);
int psp_imodel_sphere_cull_cls(const void* sphere_xyzr);
void psp_imodel_seed_cull(const RpAtomic* model, const RwMatrixTag* mat,
                          float cx, float cy, float cz, float r, int pre_cls);
int psp_ambient_pose_prepare(void* minst, RpAtomic* atomic, void* anim_ptr,
                             float anim_time, float duration);
int psp_ambient_pose_prepare_ex(void* minst, RpAtomic* atomic, void* anim_ptr,
                                float anim_time, float duration, int single_pose,
                                int eval_flags);
int psp_ambient_pose_try_render(void* minst, RpAtomic* orig_atomic, RpAtomic* bucket_atomic,
                                RwMatrixTag* mat, int pre_cls);
void psp_ambient_pose_ensure_bones(void* minst, RpAtomic* orig_atomic, RwMatrixTag* mat);
int psp_gu_pause_cache_try_blit(const void* scene_ptr, const float* cam_mat16, int qm_open);
void psp_gu_pause_cache_capture(const void* scene_ptr, const float* cam_mat16);
void psp_gu_pause_cache_release(void);
int psp_quick_menu_is_open(void);

#ifdef __cplusplus
}
#endif

#endif
