#pragma once

#include <rwplcore.h>
#include <rwcore.h>
#include <rpworld.h>
#include <rpskin.h>
#include <rphanim.h>
#include <rpmatfx.h>

#include <stdint.h>
#include "psp_render_profile.h"
#include "psp_static_geometry.h"
#include "psp_draw_distance.h"
#include "psp_room_cull.h"
#include "psp_occluder_cull.h"

#ifdef __cplusplus
extern "C" {
#endif

enum
{
    PSP_DEPTH_BIAS_WALL_DECAL   = 1u,
    PSP_DEPTH_BIAS_LAMP_GLOW    = 2u,
    PSP_DEPTH_BIAS_FROZEN_2PASS = 4u
};

// PSP GU texture metadata attached to RwRaster (via PspRasterWrap).
struct PspRasterWrap
{
    RwRaster raster;
    uint32_t gu_psm;
    uint32_t swizzled;
    uint32_t mip_count;
    uint32_t clut_count;
    uint32_t pixel_bytes;
    void* owned_blob;  // 16-byte aligned buffer holding CLUT + swizzled pixels
    void* vram_pixels; // cached copy in PSP EDRAM (valid when vram_gen matches)
    uint32_t vram_gen;
    uint32_t has_alpha; // sampled texture alpha also enables blending with opaque vertex colors
    uint32_t clear_flags, clear_color; // private camera-texture clear, never the main screen
    uint8_t vram_has_mips; // 1 when vram_pixels holds full TBP0..max_mip chain in EDRAM
    uint8_t depth_bias_flags; // precomputed PSP_DEPTH_BIAS_* bits (fits in existing pad before uint16_t)
    uint16_t vram_block_idx; // O(1) hint into PspVramCache::blocks[] (0xFFFF = unknown)
};

// Concrete RpSkin definition for PSP port
struct RpSkin
{
    RwUInt32 numBones;
    RwUInt32 numVertices;
    RwUInt32* vertexBoneIndices;
    RwMatrixWeights* vertexBoneWeights;
    RwMatrix* skinToBoneMatrices;
};

// Precomputed per-chunk AABBs (center + half-extents) for large static PSP1 meshes
// (8 tris per chunk) so world JSP atomics with 150-330m bounding spheres bypass CPU
// clipping for chunks outside the frustum or safely inside the hardware guardband.
struct PspMeshChunkBounds
{
    float cx, cy, cz;
    float ex, ey, ez;
};

struct PspMeshChunkTable
{
    uint32_t mesh_count;
    uint32_t total_chunks;
    uint32_t total_supers;
    uint32_t* mesh_chunk_offset; // [mesh_count]
    uint32_t* mesh_chunk_count;  // [mesh_count]
    uint32_t* mesh_super_offset; // [mesh_count] (each super = 8 chunks = 64 tris)
    uint32_t* mesh_super_count;  // [mesh_count]
    PspMeshChunkBounds* chunks;  // [total_chunks]
    PspMeshChunkBounds* supers;  // [total_supers]
    PspMeshChunkBounds* meshes;  // [mesh_count], conservative union of child bounds
};

// Wrapped RpGeometry with PSP extensions (skin, PSP1 GU buffer, cached skin index/color tables)
struct RpCollisionData;

struct PspGeometryWrap
{
    RpGeometry geom;
    RpSkin* skin;
    struct RpCollisionData* coll_data;
    PspGuGeomData* psp_gu_data;
    uint32_t psp_gu_size;
    void* psp_baked_skin;        // optional offline-baked PSK1 block (0x00505352)
    uint32_t psp_baked_skin_size;
    PspMeshChunkTable* psp_gu_chunks;
    struct PspOrderedStripCache* ordered_strips;
    uint8_t ordered_strips_ready;
    uint32_t* skin_baked_colors; // precomputed ABGR8888 per vertex (static lighting + preLitLum)
    uint16_t* skin_mat_indices;  // packed 16-bit triangle index list grouped by material
    uint32_t* skin_mat_offsets;  // start offset in skin_mat_indices for each material
    uint32_t* skin_mat_counts;   // index count for each material
    uint32_t skin_mat_num;
    void* skin_hw_verts;         // prebuilt PSP GE hardware-skinned vertices (up to 8 used bones)
    void* skin_hw_batch_verts;   // immutable per-batch vertex/index payload, compact GE weights
    struct PspSkinHwBatch* skin_hw_batches;
    uint32_t skin_hw_batch_count;
    uint64_t skin_hw_used_mask;  // bitmask of RpSkin bones actually referenced by GE hw path
    void* skin_inv_binds_psp;    // preconverted ScePspFMatrix4[numBones] inverse bind matrices
    void* skin_rigid_verts;      // bone-sorted 1-bone CPU skin vertices (32 B, 16-byte aligned)
    void* skin_blend_verts;      // multi-bone CPU skin vertices (48 B, 16-byte aligned)
    uint16_t* skin_bone_starts;  // [numBones + 1] start/end index in skin_rigid_verts per bone
    void* skin_bone_bounds;      // [numBones] PspSkinBoneBox bind-pose per-bone AABBs for exact GE guardband test
    uint32_t skin_rigid_count;   // number of vertices in skin_rigid_verts
    uint32_t skin_blend_count;   // number of vertices in skin_blend_verts
    uint8_t skin_hw_bones;       // 1..8 when skin_hw_verts is valid, 0 otherwise
    uint8_t skin_hw_bone_map[8]; // GE slot -> original RpSkin bone index
    uint8_t skin_hw_compact;     // 0=f32 weights+f32 UV/XYZ, 1=unused v2, 2=GU_WEIGHT_8BIT+f32 UV/XYZ, 3=PSK1 v4 (q16+c5551)
    PspGuQuant16 skin_hw_quant;  // dequantization params when skin_hw_compact == 1
    uint8_t skin_cache_ready;
    uint8_t skin_cache_from_baked; // 1 when skin_* pointers borrow into psp_baked_skin
    uint8_t skin_morph_dynamic;  // 1 when RpGeometryUnlock mutated morphTarget->verts (cutscene JDelta/morph)
    uint8_t chunk_cache_ready;
    uint8_t static_light_ready; // missing all-black prelight repaired once in owned PSP1 data
    uint8_t all_mats_alpha_255; // 1 when every material alpha is 255 with rpGEOMETRYMODULATEMATERIALCOLOR
    uint8_t coll_auto_state;    // 0=none/stream BSP, 1=auto-built BSP active, 2=ineligible
    uint8_t frozen_2pass;       // 1 when any material uses mixed opaque+translucent ice texture (b2_SW/SB_frozen)
    const void* coll_rest_verts; // rest-pose morphTarget[0].verts recorded at load time
    const void* coll_auto_verts; // verts pointer matching current auto-BSP branch planes
    uint32_t coll_auto_epoch;    // matches global anim-coll refresh epoch when refit for animated verts
    struct PspSkinSplitBatch* skin_split_batches; // runtime spatial sub-batches for huge PSK1 batches
    uint16_t* skin_split_indices;                 // reordered 16-bit indices into skin_hw_batch_verts
    uint32_t skin_split_batch_count;
    float world_anchor[3];       // 64m sector anchor subtracted from identity PSP1 v5 JSP vertices
    uint8_t has_world_anchor;    // 1 when PSP1 v5 vertices are stored relative to world_anchor
    uint32_t last_lock_mode;     // lockMode from most recent RpGeometryLock
    uint8_t uva_offset_mode;     // 0=none, 1=uniform GE UV offset (UVAModelInfo), 2=non-uniform
    uint8_t uva_base_saved;      // 1 once 3 anchor UVs are captured before first texcoord lock
    float uva_base_uv[3][2];     // original UVs at indices {0, numVerts/2, numVerts-1}
    float uva_u_off, uva_v_off;  // uniform delta applied via GE hardware UV offset
};

// Wrapped RwFrame with HAnim hierarchy pointer
struct PspFrameWrap
{
    RwFrame frame;
    RpHAnimHierarchy* hierarchy;
};

// Wrapped RpMaterial with MatFX state
struct PspMaterialWrap
{
    RpMaterial mat;
    RpMatFXMaterialFlags matfx_flags;
    RwTexture* env_tex;
    RwReal env_coeff;
};

// Wrapped RpClump keeping track of allocated frame list so destroy is leak-free
struct PspClumpWrap
{
    RpClump clump;
    RwFrame** owned_frames;
    RwInt32 owned_frame_count;
    void* psp_env_pvs;        // optional offline-baked PVS1 block (0x00505353)
    uint32_t psp_env_pvs_size;
    void* psp_simp_batch;     // optional offline-baked PSB1 static SIMP batches (0x00505354)
    uint32_t psp_simp_batch_size;
};

// Internal stats & lookup helpers
void psp_rw_reset_loader_stats(void);
void psp_rw_get_loader_stats(uint32_t* out_txds, uint32_t* out_clumps,
                             uint32_t* out_geoms, uint32_t* out_skins);
RwTexture* psp_rw_lookup_texture_by_name(const char* name);

// PSP GU renderer lifecycle & telemetry (implemented in rw_gu.cpp)
struct PspGuFrameStats
{
    uint32_t draws;
    uint32_t culled;
    uint32_t clipped_tris;
    uint32_t submitted_tris;
    uint32_t skinned_draws;
    uint32_t hw_skinned_draws;
    uint32_t anim_uv_draws;
    uint32_t im2d_draws;
    uint32_t im3d_draws;
    uint32_t ptank_draws;
    uint32_t ptank_particles;
    uint32_t indexed_sprite_batches, indexed_sprite_quads;
    uint32_t frames;
    uint32_t gpu_wait_us;
    uint32_t vblank_wait_us;
    uint32_t midframe_flushes;
    uint32_t skin_us;
    uint32_t clip_us;
    uint32_t static_fast_tris;
    uint32_t static_clip_tris;
    uint32_t chunk_culled_tris;
    float near_z;
    uint32_t static_total_us, static_submit_us, static_submit_calls, static_clip_us;
    uint32_t mesh_tests, mesh_rejects, mesh_inside;
    uint32_t env_group_tests, env_group_culled_atomics, env_group_inside_atomics, early_prop_lods, subpixel_props, pickup_culls, anim_eval_skips;
    uint32_t pvs_rejects, simp_batch_draws;
    uint32_t vram_avoided_searches;
    uint32_t texture_binds, texture_bind_us, texture_upload_bytes, mip_binds, alpha_bucket_draws;
    float draw_distance;
    uint32_t distance_sphere_rejects;
    int room_zone;
    uint32_t room_sphere_rejects;
    uint32_t kitchen_portals_active, kitchen_portal_atomics, kitchen_portal_meshes;
    uint32_t occluder_active;
    uint32_t occluder_sphere_rejects;
    uint32_t occluder_aabb_rejects;
    uint32_t skin_batch_refs, skin_batch_vertices, skin_batch_weights, skin_batch_bytes;
    uint32_t skin_bone_uploads, skin_bone_reuses, skin_bones_built, skin_bones_reused;
    uint32_t vram_hits, vram_misses, vram_evicts, vram_bytes, vram_peak_bytes, vram_budget_bytes;
    uint32_t vram_main_ram_draws, vram_oversized;
    PspSkinProfileStats skin_profile;
};

struct PspCollideStats
{
    uint32_t env_sphere_queries;
    uint32_t env_sphere_hits;
    uint32_t model_sphere_queries;
    uint32_t model_sphere_hits;
    uint32_t env_ray_queries;
    uint32_t env_ray_hits;
    uint32_t model_ray_queries;
    uint32_t model_ray_hits;
};

void psp_collide_reset_stats(void);
void psp_collide_get_stats(PspCollideStats* out);

void psp_gu_init(void);
void psp_gu_shutdown(void);
void psp_gu_vram_invalidate(void);
void psp_gu_vram_release(void* vram_ptr);
void psp_gu_on_raster_destroy(RwRaster* raster);
void psp_gu_on_scene_change(void);
void psp_model_on_scene_change(void);
void psp_gu_camera_texture_reserve(int delta);
int psp_rw_camera_texture_prepare(RwRaster* raster);
int  psp_gu_is_active(void);
void psp_gu_get_frame_stats(PspGuFrameStats* out);
void psp_gu_set_render_profile(int enabled);
void psp_gu_set_skin_submit(int enabled); // startup only, before geometry caches exist
void psp_gu_set_skin_w8(int enabled);     // startup only, before geometry caches exist
void psp_gu_static_world_begin(void);
void psp_env_set_group_cull(bool enabled);
RwFrustumTestResult psp_gu_env_group_visibility(const RwCamera* camera, const RwSphere& sphere, unsigned count);
bool psp_gu_env_group_occluded(const RwCamera* camera, const RwSphere& sphere, unsigned count);
RwFrustumTestResult psp_gu_env_inside_sphere_result(const RwCamera* camera, const RwSphere& sphere);
void psp_gu_sky_projection(bool extend);
void psp_gu_set_vram_retry_cache(bool enabled);
void psp_gu_profile_vram_bypass(bool bypass);
void psp_gu_profile_alpha_bucket(bool end);
void psp_gu_static_world_end(void);
void psp_gu_set_kitchen_portals(int enabled);
void psp_gu_set_indexed_sprites(int enabled);
void psp_gu_kitchen_portals_begin(const char* scene, int eligible);
void psp_gu_kitchen_portals_end(void);
bool psp_gu_kitchen_portals_active(void);
bool psp_gu_kitchen_portal_occludes(const RwSphere& sphere);
void psp_gu_set_room_cull(int enabled);
void psp_gu_room_cull_begin(const char* scene, int eligible);
void psp_gu_room_cull_end(void);
void psp_gu_set_occluder_cull(int enabled);
void psp_gu_occluder_cull_begin(const char* scene, int eligible);
void psp_gu_occluder_cull_end(void);
uint32_t psp_gu_get_cull_epoch(void);
float psp_gu_active_near_z(void);
float psp_gu_active_draw_distance_radial(void);
unsigned int psp_gu_shadow_depth_offset(unsigned int offset);
int psp_gu_is_crowd_mode(void);
void psp_gu_set_draw_distance(float distance);
void psp_gu_set_draw_distance_range(float min_distance, float max_distance);
void psp_gu_set_scene_draw_floor(float floor_distance);
void psp_gu_set_scene_draw_default_cap(float cap_distance);
void psp_gu_set_fps_cap(int fps_cap);
void psp_gu_set_scene_slide_mode(int is_slide_scene);
void psp_gu_wait_idle_for_rebase(void);
void psp_env_sync_world_anchor(float cam_x, float cam_y, float cam_z);
int psp_port_get_player_pos(float* out_x, float* out_y, float* out_z);
void psp_gu_update_adaptive_draw_distance(uint32_t frame_work_us);
void psp_gu_set_distance_full_bg(int full_bg);
void psp_gu_world_distance_begin(int eligible, uint32_t fog_argb);
void psp_gu_world_distance_end(void);
void psp_gu_set_anim_lod_distant(int allow);
void psp_quick_menu_init(float init_draw_min, float init_draw_max);
void psp_quick_menu_set_scene(const char* scene_tag, int eligible);
void psp_quick_menu_note_cpu_us(uint32_t cpu_us);
void psp_quick_menu_flush_saves(int force);
int  psp_quick_menu_process_pad(uint32_t buttons, float stick_x, float stick_y, uint32_t* out_buttons);
int  psp_quick_menu_wants_render(void);
void psp_quick_menu_on_frame_present(uint32_t fallback_work_us, float live_draw_dist, int draw_active);
void psp_quick_menu_render_gu(void);
void psp_gu_set_perf_sample(int enabled);
void psp_gu_set_mipmap_mode(int mode);
void psp_gu_set_vram_mips_enabled(int enabled);
void psp_gu_set_async_present(int enabled);
void psp_gu_set_triple_buffer(int enabled);
void psp_gu_sync_pending(void);
void psp_gu_finish_present(void);
int  psp_gu_sphere_visible(float x, float y, float z, float r);
int  psp_gu_capture_screenshot(const char* path);
RpAtomic* psp_gu_render_atomic_ex(RpAtomic* atomic, const RwMatrix* ltm_override, int pre_sphere_cls);
RpAtomic* psp_gu_render_env_atomic(RpAtomic* atomic, int pre_sphere_cls);
void psp_gu_render_static_batch(PspGeometryWrap* gw, const RwSphere& world_sph, int pre_sphere_cls);
void psp_gu_note_pvs_reject(void);
void psp_gu_note_simp_batch_draw(void);
void psp_gu_draw_world_shadow_tris(const void* bf_verts, unsigned count,
                                   float minx, float miny, float minz,
                                   float maxx, float maxy, float maxz);

// RenderWare GU callbacks exported to rw_stubs.cpp
RwBool psp_gu_render_state_set(RwRenderState state, void* value);
RwBool psp_gu_render_state_get(RwRenderState state, void* value);
RwBool psp_gu_im2d_render_primitive(RwPrimitiveType primType, RwIm2DVertex* vertices, RwInt32 numVertices);
RwBool psp_gu_im2d_render_indexed_primitive(RwPrimitiveType primType, RwIm2DVertex* vertices, RwInt32 numVertices,
                                           RwImVertexIndex* indices, RwInt32 numIndices);
RwCamera* psp_gu_camera_begin_update(RwCamera* cam);
RwCamera* psp_gu_camera_end_update(RwCamera* cam);
RpAtomic* psp_gu_ptank_render_callback(RpAtomic* atomic);
RxPipeline* psp_rw_get_anim_uv_pipeline(void);
void psp_gu_geometry_on_lock(RpGeometry* geom, RwInt32 lockMode);
void psp_gu_geometry_on_verts_modified(RpGeometry* geom);
void psp_gu_geometry_release_tint(RpGeometry* geom);
void psp_gu_on_hierarchy_destroy(RpHAnimHierarchy* hierarchy);
void psp_gu_set_fbmsk(uint32_t abgr);
void psp_gu_prewarm_skin_cache(PspGeometryWrap* gw);
void psp_gu_get_skin_prewarm_stats(uint32_t* baked_out, uint32_t* built_out);
void psp_rw_ensure_coll_bsp(RpGeometry* geom);
void psp_rw_bump_anim_coll_epoch(void);
int  psp_cutscene_is_active(void);
int  psp_camera_is_convers(void);

#ifdef __cplusplus
}
#endif
