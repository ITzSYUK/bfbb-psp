#include "rw_psp_internal.h"
#include "psp_prop_lod.h"
#include "psp_skin_palette.h"
#include "psp_ge_submit.h"
#include "psp_cache_handoff.h"
#include "psp_ordered_strip.h"
#include "psp_kitchen_portals.h"
#include "psp_hb03_portals.h"
#include "psp_ui_layout.h"
#include "psp_vram_cache.h"
#include "psp_edram.h"
#include "psp_inline_clip.h"
#include "psp_scratchpad.h"
#include "psp_vfpu.h"
#include "psp_async_present.h"
#include "psp_hw_safety.h"
#include "psp_skin_scalar.h"
#include "psp_skin_bounds.h"
#include "psp_baked_skin.h"
#include "psp_skin_split.h"
#include "psp_anim_lod.h"
#include "psp_update_lod.h"
#include "psp_bone_cache.h"
#include "psp_cam_rel.h"
#include "psp_depth_state.h"
#include "psp_mipmaps.h"
#include "psp_zfight_fix.h"
#include "psp_blend_fix.h"
#include "psp_csn_near.h"
#include "psp_ambient_pose.h"
#include "psp_model_render2d.h"
#include "psp_ptank_fast.h"
#include <rpptank.h>

extern "C" {
#include "platform.h"
#include "view_clip.h"
}

#include <pspdisplay.h>
#include <pspge.h>
#include <pspgu.h>
#include <pspgum.h>
#include <pspkernel.h>
#include <pspvfpu.h>

#include <math.h>
#include <float.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <malloc.h>
#include <string.h>

// Engine UV animation globals defined in external/bfbb-zcanann/src/SB/Core/x/xFX.cpp
extern float xFXanimUVRotMat0[2];
extern float xFXanimUVRotMat1[2];
extern float xFXanimUVTrans[2];
extern float xFXanimUVScale[2];
extern float xFXanimUV2PRotMat0[2];
extern float xFXanimUV2PRotMat1[2];
extern float xFXanimUV2PTrans[2];
extern float xFXanimUV2PScale[2];
extern RwTexture* xFXanimUV2PTexture;
extern int zcam_fly;

extern "C" {
static unsigned lamp_glow_depth_offset(const RwTexture* tex);
}

namespace
{
enum
{
    PSP_SCR_WIDTH = psp_ui::screen_width,
    PSP_SCR_HEIGHT = psp_ui::screen_height,
    PSP_BUF_STRIDE = 512,
    PSP_COLOR_BYTES = PSP_BUF_STRIDE * PSP_SCR_HEIGHT * 2, // 272 KiB (GU_PSM_5650)
    VRAM_TEX_OFFSET = PSP_COLOR_BYTES * 3,                 // 816 KiB (draw + disp + depth)
    VRAM_TEX_BUDGET = (2 * 1024 * 1024) - VRAM_TEX_OFFSET, // 1232 KiB EDRAM texture cache
    RTT_STRIDE = 256,
    RTT_BYTES = RTT_STRIDE * RTT_STRIDE * 2,
    RTT_OFFSET = (2 * 1024 * 1024) - RTT_BYTES,
    GU_LIST_WORDS = 65536,       // 256 KiB display list
    CLIP_SCRATCH_VERTS = 32768,  // ~768 KiB BfVertex scratch (24 B each)
    SKIN_SCRATCH_VERTS = 8192,   // ~192 KiB BfVertex scratch for CPU skinning / xform
    IM_SCRATCH_VERTS = 4096,     // ~96 KiB Im2D / Im3D scratch
    PSP_CHUNK_TRIS = 8,          // 8-tri AABB chunks under 64-tri superchunks (tightest bounds -> minimal CPU clip; adjacent clean chunks merge into one HW run)
    PSP_CHUNK_VERTS = PSP_CHUNK_TRIS * 3,
    PSP_SUPER_CHUNKS = 8         // 8 x 8 = 64 tris per superchunk
};
typedef char StripChunkInvariant[(PSP_CHUNK_VERTS == PSP_STRIP_BLOCK) ? 1 : -1];
typedef char EdramColorSizeInvariant[((unsigned)PSP_EDRAM_COLOR_BYTES == (unsigned)PSP_COLOR_BYTES) ? 1 : -1];
typedef char EdramRttSizeInvariant[((unsigned)PSP_EDRAM_RTT_BYTES == (unsigned)RTT_BYTES) ? 1 : -1];
typedef char EdramListSizeInvariant[((unsigned)PSP_EDRAM_LIST_BYTES == (unsigned)GU_LIST_WORDS * 4u) ? 1 : -1];
typedef char EdramClipSizeInvariant[((unsigned)PSP_EDRAM_CLIP_BYTES == (unsigned)CLIP_SCRATCH_VERTS * sizeof(BfVertex)) ? 1 : -1];
static const unsigned kOrderedStripBudget = 512u * 1024u;
static bool s_ordered_strips_enabled = true;
static unsigned s_strip_live, s_strip_peak, s_strip_builds;
static uint64_t s_strip_list_refs, s_strip_refs, s_strip_draws;
static uint64_t s_world_list_refs, s_world_actual_refs;
static void* allocate_ordered_strips(unsigned bytes) { return RwMalloc(bytes); }
static void release_ordered_strips(PspGeometryWrap* gw)
{
    if (gw->ordered_strips) {
        s_strip_live -= gw->ordered_strips->bytes;
        RwFree(gw->ordered_strips); gw->ordered_strips = NULL;
    }
}

struct PspIm2DVertexGu
{
    float u, v;
    uint32_t color;
    float x, y, z;
};
typedef char EdramImSizeInvariant[((unsigned)PSP_EDRAM_IM_BYTES == (unsigned)IM_SCRATCH_VERTS * sizeof(PspIm2DVertexGu)) ? 1 : -1];

// Bone-sorted 1-bone CPU skinning vertex (32 B, 16-byte aligned for single lv.q VFPU load)
struct PspSkinRigidVert
{
    float x, y, z, w;
    float u, v;
    uint32_t color;
    uint32_t pad;
};

// Multi-bone (2..4 weights) CPU skinning vertex (48 B, 16-byte aligned)
struct PspSkinBlendVert
{
    float x, y, z, w;
    float u, v;
    uint32_t color;
    uint32_t bone_packed;
    float w0, w1, w2, w3;
};

static unsigned int* s_gu_list_fallback = NULL;
static unsigned int* s_gu_list_ptr = NULL;
static uint32_t s_gu_list_bytes = 0u;
static PspEdramLayout s_edram_layout = {};
static uint32_t s_rtt_offset = RTT_OFFSET;
static bool s_clip_buf_owned = false;
static bool s_im_buf_owned = false;
static bool s_clip_buf_uncached = false;

static inline void writeback_clip_range(const void* ptr, size_t bytes)
{
    if (!s_clip_buf_uncached && bytes > 0u)
    {
        sceKernelDcacheWritebackRange(ptr, (unsigned int)bytes);
    }
}

static inline const BfVertex* publish_clip_verts(const BfVertex* dst, size_t count)
{
    if (!s_clip_buf_uncached && count > 0u)
    {
        sceKernelDcacheWritebackRange(dst, (unsigned int)(count * sizeof(BfVertex)));
    }
    return dst;
}
static BfVertex s_world_tri_tmp[1536];
typedef char psp_sp_mat4_size_ok[(sizeof(ScePspFMatrix4) == sizeof(float[16])) ? 1 : -1];
static bool s_skin_submit_optimized = true;
static bool s_skin_w8_enabled = true;
static struct pspvfpu_context* s_vfpu_ctx = NULL;
static RxPipeline s_anim_uv_pipeline;

// Per-frame bone matrix cache to avoid recomputing identical bone palettes across sibling sub-atomics
static uint32_t s_bone_cache_frame = 0xFFFFFFFFu;
static const RwMatrix* s_bone_cache_hier = NULL;
static const RwMatrix* s_bone_cache_inv = NULL;
static uint32_t s_bone_cache_count = 0;
static uint64_t s_bone_cache_mask = 0;
static bool s_bone_cache_baked = false;
static RwMatrix s_bone_cache_m0;
static RwMatrix s_bone_cache_m1;

// Global 8-slot hardware GE bone-matrix register cache (GU_BONE_MATRIX[0..7]).
// Tracks per-bone epochs so sibling sub-atomics sharing (hier, inv) skip redundant
// sceGuBoneMatrix writes (13 cmd words each) without risking stale poses.
struct PspGuBoneSlotCache
{
    const RwMatrix* hier;
    const RwMatrix* inv;
    uint32_t bone_epoch;
    uint8_t bone_idx;
    uint8_t valid; // 0 = invalid, 1 = scale 1.0f, 2 = scale 16.0f (PSK1 v4)
};
static PspGuBoneSlotCache s_gu_bone_slots[8];
static uint32_t s_bone_cache_gen = 1u;
static uint32_t s_bone_wrap_count = 0u;
static uint32_t s_bone_mat_epoch[64];

static inline void invalidate_gu_bone_slots()
{
    memset(s_gu_bone_slots, 0, sizeof(s_gu_bone_slots));
}

static inline uint32_t alloc_bone_epoch()
{
    ++s_bone_cache_gen;
    if (s_bone_cache_gen == 0u)
    {
        s_bone_cache_gen = 1u;
        ++s_bone_wrap_count;
        memset(s_bone_mat_epoch, 0, sizeof(s_bone_mat_epoch));
        invalidate_gu_bone_slots();
    }
    return s_bone_cache_gen;
}

static inline void bump_bone_mat_epoch(uint32_t bone_idx)
{
    const uint32_t ep = alloc_bone_epoch();
    if (bone_idx < 64u) s_bone_mat_epoch[bone_idx] = ep;
}

// Cross-frame bone matrix cache (16 slots x <=12 bones = 13.25 KiB, fits inside 16 KiB L1 D-cache)
// storing exact 12-float affine inputs for every cached bone so reuse is strictly guaranteed.
enum { PSP_BONE_LRU_SLOTS = 16, PSP_BONE_LRU_MAX_BONES = 12 };
typedef char psp_bone_lru_slots_sync[(PSP_BONE_LRU_SLOTS == PSP_BONE_CACHE_SLOTS &&
                                      PSP_BONE_LRU_MAX_BONES == PSP_BONE_CACHE_MAX_BONES) ? 1 : -1];
typedef PspBoneCacheSlot<ScePspFMatrix4> PspBoneLruSlot;
static PspBoneLruSlot s_bone_lru[PSP_BONE_LRU_SLOTS];
static PspAmbientPoseCache s_ambient_pose_cache;
static uint8_t* s_pause_raw = NULL;
static uint8_t* s_pause_buf = NULL;
static bool s_pause_valid = false;
static const void* s_pause_scene = NULL;
static float s_pause_cam[16];
static float s_pause_dd = -1.0f;
static unsigned s_pause_resume_gen = 0u;
static uint32_t s_pause_blits = 0u;
static uint32_t s_pause_caps = 0u;
static const uint32_t kPauseBufBytes = 512u * 272u * 2u;

static BfVertex s_clip_cam_stage[288];

// Dedicated per-frame ring buffer for indexed Im3D particle draws (GE reads indices asynchronously).
enum { PSP_IM3D_IDX_CAP = 8192 };
static uint16_t s_im3d_idx_buf[PSP_IM3D_IDX_CAP] __attribute__((aligned(64)));
static uint32_t s_im3d_idx_used = 0;

// Hardware material color modulation via PSP GE GU_LIGHTING (0 lights, ColorMaterial=GU_AMBIENT,
// ModelColor emissive=0, sceGuAmbient=mat_col): out_rgba = clamp(vertex_rgba * ambient_rgba).
static bool s_hw_mod_enabled = false;
static uint32_t s_hw_mod_abgr = 0xFFFFFFFFu;

// Per-instance RGBA override (replaces CPU RpMaterial mutation in xModelSetMaterialAlpha/Mul/Reset).
struct PspInstanceColorMod
{
    bool active;
    bool has_rgb;
    bool has_alpha;
    uint8_t alpha;
    float rm, gm, bm;
};
static PspInstanceColorMod s_inst_mod = { false, false, false, 255u, 1.0f, 1.0f, 1.0f };

// Per-frame skinned vertex cache in s_clip_buf for double-pass alpha models (e.g. front+back 0x30)
static uint32_t s_skin_vcache_frame = 0xFFFFFFFFu;
static const PspGeometryWrap* s_skin_vcache_gw = NULL;
static const RwMatrix* s_skin_vcache_hier = NULL;
static uint32_t s_skin_vcache_mod = 0xFFFFFFFFu;
static BfVertex* s_skin_vcache_ptr = NULL;
static RwMatrix s_skin_vcache_m0;
static RwMatrix s_skin_vcache_m1;

// Per-frame s_skin_buf cache for double-pass CPU-clipped skinned models (pre_cls == 0).
static uint32_t s_skin_cpu_vcache_frame = 0xFFFFFFFFu;
static const PspGeometryWrap* s_skin_cpu_vcache_gw = NULL;
static const RwMatrix* s_skin_cpu_vcache_hier = NULL;
static bool s_skin_cpu_vcache_baked = false;
static RwV3d s_skin_cpu_vcache_ltm_pos = { 0.0f, 0.0f, 0.0f };
static RwMatrix s_skin_cpu_vcache_m0;
static RwMatrix s_skin_cpu_vcache_m1;
static int s_skin_cpu_vcache_cls = 0;
static unsigned s_skin_cpu_vcache_gmask = 0x3Du;

// Active UV animation state (xFXanimUV) and global UV16 mode (PSP1 v6 / PSK1 v4)
static bool s_uv_xform_active = false;
static bool s_uv_use_matrix = false;
static bool s_gu_tex_q16_active = false;
static float s_uv_sx = 1.0f;
static float s_uv_sy = 1.0f;
static float s_uv_tx = 0.0f;
static float s_uv_ty = 0.0f;
static ScePspFMatrix4 __attribute__((aligned(16))) s_uv_mat;

static bool s_gu_initialized = false;
static bool s_gu_list_open = false;
static bool s_in_frame = false;
static bool s_async_present_config = true;
static bool s_triple_buffer_config = false;
static PspAsyncPresentState s_async_present = {};
static PspTripleBufferState s_triple_buffer = {};
static uint32_t s_fps_cap_min_vblanks = 1u;
static uint32_t s_db_last_present_vcount = 0u;
static bool s_db_has_presented = false;
static uint32_t s_vram_tex_offset = VRAM_TEX_OFFSET;
static uint32_t s_vram_tex_budget = VRAM_TEX_BUDGET;
static int s_offscreen_cam_depth = 0;
static RwCamera* s_active_cam = NULL;
static RwRaster* s_rtt_raster = NULL;
static int s_camera_textures = 0;
static void* s_screen_draw_buffer = NULL;
static int s_target_width = PSP_SCR_WIDTH, s_target_height = PSP_SCR_HEIGHT;
enum PspModelState
{
    PSP_MODEL_CUSTOM = 0,
    PSP_MODEL_CAM_ORIGIN = 1,
    PSP_MODEL_WORLD = 2,
    PSP_MODEL_WORLD_ANCHOR = 3
};
static PspModelState s_model_state = PSP_MODEL_CUSTOM;
static ScePspFMatrix4 s_world_model_mat;
static float s_world_anchor_x = 0.0f;
static float s_world_anchor_y = 0.0f;
static float s_world_anchor_z = 0.0f;
static bool s_scene_slide_mode = false;
static bool s_rebegin_valid = false;
static RwCamera* s_rebegin_cam = NULL;
static RwMatrix s_rebegin_ltm = {};
static float s_rebegin_near_z = 0.0f;
static float s_rebegin_far_z = 0.0f;
static float s_rebegin_tan_x = 0.0f;
static float s_rebegin_tan_y = 0.0f;
static int s_cull_mode = -1; // -1=unknown, 0=none, 1=back, 2=front
static unsigned int s_depth_offset = 0;

static BfVertex* s_clip_buf = NULL;
static size_t s_clip_used = 0;

static BfVertex* s_skin_buf = NULL;
static PspIm2DVertexGu* s_im_buf = NULL;
static size_t s_im_used = 0;

static void* s_render_states[64];
static RwRaster* s_bound_raster = NULL;
static uint32_t s_bound_filter_addr = 0xFFFFFFFFu;
static void* s_bound_palette = NULL;
static bool s_tex_enabled = false;
static bool s_bound_unbacked_raster = false;
static RwRaster* s_pending_rs_raster = NULL;
static uint32_t s_pending_rs_filter_addr = 0x00001102u;
static bool s_rs_raster_dirty = false;

inline void clear_pending_rs_raster()
{
    s_rs_raster_dirty = false;
    s_pending_rs_raster = NULL;
    s_pending_rs_filter_addr = 0x00001102u;
}

static uint32_t s_pending_clear_flags = 0;
static uint32_t s_pending_clear_color = 0xFF241810u;
static bool s_frame_color_cleared = false;

struct PspFastPlane
{
    float x, y, z, d;
    float ax, ay, az;
};

typedef char psp_sp_plane_size_ok[(sizeof(BfPlane) == sizeof(PspScratchPlane) &&
                                   sizeof(PspFastPlane) == sizeof(PspScratchFastPlane)) ? 1 : -1];
#define s_clip_planes ((BfPlane*)psp_scratchpad()->clip_planes)
#define s_guard_planes ((BfPlane*)psp_scratchpad()->guard_planes)
#define s_fast_clip_planes ((PspFastPlane*)psp_scratchpad()->fast_clip)
#define s_fast_guard_planes ((PspFastPlane*)psp_scratchpad()->fast_guard)
#define s_simd_clip_planes (*(PspSimdPlane4*)&psp_scratchpad()->simd_clip)
#define s_simd_guard_planes (*(PspSimdPlane4*)&psp_scratchpad()->simd_guard)
static BfPlane s_cached_anchor_guard[6];
static PspFastPlane s_cached_anchor_fast_guard[6];
static float s_cached_anchor_x = 0.0f;
static float s_cached_anchor_y = 0.0f;
static float s_cached_anchor_z = 0.0f;
static uint32_t s_cached_anchor_epoch = 0u;
static bool s_cached_anchor_planes_valid = false;
static bool s_clip_planes_valid = false;
static float s_cam_width = 640.0f;
static float s_cam_height = 480.0f;
static float s_active_near_z = 0.35f;
static PspDrawDistance s_draw_distance = {};
static PspAdaptiveDrawDistance s_adaptive_distance = {};
static PspRoomCull s_room_cull = { true, false, -1, { 0, 0, 0, 0, 0, 0 } };
static PspOccluderCull s_occluder_cull = { true, 0, {} };
static PspAnimLodState s_anim_lod = {};
static bool s_anim_lod_allow_distant = true;
static PspKitchenPortals s_kitchen_portals = {};
static PspHb03Portals s_hb03_portals = {};
static bool s_kitchen_portals_enabled;
static bool s_indexed_sprites_enabled;
static uint32_t s_distance_fog_argb = 0xFF75B9CCu;
static bool s_distance_fog_suppressed = false;
static bool s_distance_full_bg = false;
static bool s_fog_additive_active = false;
static float s_applied_fog_near = -1.0f;
static float s_applied_fog_far = -1.0f;
static uint32_t s_applied_fog_abgr = 0xFFFFFFFFu;
static int s_applied_fog_enabled = -1;
static void sync_fog_for_blend(bool additive);
static void apply_fog_state();
static void invalidate_fog_hw_cache();

// Adaptive near-plane state for cutscenes: allows 0.05m close-ups (e.g. Plankton in HB00)
// without slicing faces, while raising near_z up to 2.5m on distant exterior shots
// (e.g. Squidward/SpongeBob houses at 27..35m) to maximize 16-bit PSP depth precision.
static RwV3d s_cam_pos = { 0.0f, 0.0f, 0.0f };
static RwV3d s_cam_right = { 1.0f, 0.0f, 0.0f };
static RwV3d s_cam_up = { 0.0f, 1.0f, 0.0f };
static RwV3d s_cam_at = { 0.0f, 0.0f, 1.0f };
static float s_cam_tan_x = 1.0f;
static float s_cam_tan_y = 0.577f;
static bool s_csn_prev_valid = false;
static RwV3d s_csn_prev_pos = { 0.0f, 0.0f, 0.0f };
static RwV3d s_csn_prev_at = { 0.0f, 0.0f, 1.0f };
static float s_csn_near_z = 0.35f;
static float s_csn_prev_min_z = 1e9f;
static float s_csn_cur_min_z = 1e9f;
static bool s_csn_track_z = false;
static bool s_csn_active_frame = false;
static uint32_t s_csn_frames_since_cut = 0;

static uint8_t* s_vram_base = NULL;
static PspVramCache s_vram_cache;
static bool s_vram_retry_cache = true;
static bool s_profile_vram_bypass;
static bool s_vram_reset_pending = false;
static bool s_bound_in_vram = false;
static uint64_t s_vram_total_hits = 0;
static uint64_t s_vram_total_misses = 0;
static uint64_t s_vram_total_main_ram_draws = 0;
static uint64_t s_vram_total_oversized = 0;
inline void note_tex_draw()
{
    if (s_tex_enabled && !s_bound_in_vram) ++s_vram_total_main_ram_draws;
}

static PspGuFrameStats s_cur_stats;
static uint32_t s_bad_ge_matrices = 0;

static const ScePspFMatrix4 kIdentGeMat = {
    { 1.0f, 0.0f, 0.0f, 0.0f },
    { 0.0f, 1.0f, 0.0f, 0.0f },
    { 0.0f, 0.0f, 1.0f, 0.0f },
    { 0.0f, 0.0f, 0.0f, 1.0f }
};

static __attribute__((noinline)) void safe_gu_set_model_matrix(const ScePspFMatrix4* m)
{
    if (__builtin_expect(psp_ge_emit_model_matrix(&m->x.x), 1))
    {
        return;
    }
    ++s_bad_ge_matrices;
    psp_ge_emit_model_matrix(&kIdentGeMat.x.x);
}

static __attribute__((noinline)) void upload_gu_bone_slot_miss(
    unsigned slot, uint8_t bone_idx, const RwMatrix* hier, const RwMatrix* inv,
    bool allow_reuse, uint32_t ep, const ScePspFMatrix4* mat, uint8_t want_state)
{
    PspGuBoneSlotCache& sc = s_gu_bone_slots[slot];
    // s_bone_mats[] entries are sanitized with psp_ge_matrix4x3_is_finite() once when computed.
    const bool emitted = psp_ge_emit_bone_matrix_trusted_ex(slot, &mat->x.x, want_state == 2u);
    if (emitted && allow_reuse && hier && inv && ep != 0u)
    {
        sc.hier = hier;
        sc.inv = inv;
        sc.bone_epoch = ep;
        sc.bone_idx = bone_idx;
        sc.valid = want_state;
    }
    else
    {
        sc.valid = 0u;
    }
    ++s_cur_stats.skin_bone_uploads;
}

static inline void upload_gu_bone_slot(unsigned slot, uint8_t bone_idx,
                                       const RwMatrix* hier, const RwMatrix* inv,
                                       bool allow_reuse, const ScePspFMatrix4* mat,
                                       uint8_t want_state = 1u)
{
    if (slot >= 8u) return;
    const PspGuBoneSlotCache& sc = s_gu_bone_slots[slot];
    const uint32_t ep = (bone_idx < 64u) ? s_bone_mat_epoch[bone_idx] : 0u;
    if (allow_reuse && sc.valid == want_state && sc.hier == hier && sc.inv == inv &&
        sc.bone_idx == bone_idx && sc.bone_epoch == ep && ep != 0u)
    {
        ++s_cur_stats.skin_bone_reuses;
        return;
    }
    upload_gu_bone_slot_miss(slot, bone_idx, hier, inv, allow_reuse, ep, mat, want_state);
}

struct PspAsyncGeSyncFn
{
    void operator()() const
    {
        uint64_t t0 = platform_time_us();
        sceGuSync(GU_SYNC_FINISH, GU_SYNC_WHAT_DONE);
        s_cur_stats.gpu_wait_us += (uint32_t)(platform_time_us() - t0);
        s_vram_cache.on_ge_sync();
    }
};

struct PspTbGetVcountFn
{
    uint32_t operator()() const { return (uint32_t)sceDisplayGetVcount(); }
};

struct PspTbWaitVblankFn
{
    void operator()() const
    {
        uint64_t vblank_start = platform_time_us();
        sceDisplayWaitVblankStart();
        s_cur_stats.vblank_wait_us += (uint32_t)(platform_time_us() - vblank_start);
    }
};

struct PspTbSetFbFn
{
    void operator()(uint32_t idx) const
    {
        uint8_t* const edram = (uint8_t*)sceGeEdramGetAddr();
        sceDisplaySetFrameBuf(edram + (size_t)idx * (size_t)PSP_COLOR_BYTES,
                              PSP_BUF_STRIDE, PSP_DISPLAY_PIXEL_FORMAT_565,
                              PSP_DISPLAY_SETBUF_NEXTFRAME);
    }
};

struct PspAsyncSwapFn
{
    void operator()() const
    {
        const uint32_t min_vb = s_fps_cap_min_vblanks;
        if (s_triple_buffer.enabled)
        {
            const uint32_t next_idx = s_triple_buffer.swap(
                PspTbGetVcountFn(), PspTbWaitVblankFn(), PspTbSetFbFn(), min_vb);
            s_screen_draw_buffer = (void*)(uintptr_t)(next_idx * PSP_COLOR_BYTES);
            s_frame_color_cleared = false;
            return;
        }
        uint64_t vblank_start = platform_time_us();
        sceDisplayWaitVblankStart();
        uint32_t vc = (uint32_t)sceDisplayGetVcount();
        if (s_db_has_presented && min_vb > 1u)
        {
            uint32_t waited = 1u;
            while ((uint32_t)(vc - s_db_last_present_vcount) < min_vb && waited < min_vb + 2u)
            {
                sceDisplayWaitVblankStart();
                vc = (uint32_t)sceDisplayGetVcount();
                ++waited;
            }
        }
        s_db_last_present_vcount = vc;
        s_db_has_presented = true;
        s_cur_stats.vblank_wait_us += (uint32_t)(platform_time_us() - vblank_start);
        s_screen_draw_buffer = sceGuSwapBuffers();
        s_frame_color_cleared = false;
    }
};

static inline void sync_async_ge_early()
{
    if (s_async_present.ge_pending)
        s_async_present.sync_ge_only(PspAsyncGeSyncFn(), true);
}

static volatile int s_gu_power_quiesced = 1;
static volatile uint32_t s_gu_suspend_quiesces = 0u;

static inline void finish_async_present_if_pending()
{
    if (s_async_present.ge_pending || s_async_present.swap_pending)
        s_async_present.finish_present(PspAsyncGeSyncFn(), PspAsyncSwapFn());
    if (!s_gu_list_open && !s_async_present.ge_pending)
    {
        __asm__ volatile("" ::: "memory");
        s_gu_power_quiesced = 1;
    }
}

static void quiesce_gu_if_power_suspended()
{
    if (!platform_power_suspended()) return;
    if (s_gu_list_open)
    {
        sceGuFinish();
        s_gu_list_open = false;
        s_rebegin_valid = false;
        sceGuSync(GU_SYNC_FINISH, GU_SYNC_WHAT_DONE);
        s_vram_cache.on_ge_sync();
    }
    if (s_async_present.ge_pending)
    {
        s_async_present.sync_ge_only(PspAsyncGeSyncFn(), false);
    }
    s_async_present.swap_pending = false;
    __asm__ volatile("" ::: "memory");
    s_gu_power_quiesced = 1;
    ++s_gu_suspend_quiesces;
    while (platform_power_suspended() && platform_running())
    {
        sceKernelDelayThread(16000u);
    }
    (void)psp_edram_verify_after_event("resume");
    const uint32_t vc_resume = (uint32_t)sceDisplayGetVcount();
    if (s_triple_buffer.enabled)
    {
        s_triple_buffer.last_present_vcount = vc_resume;
    }
    s_db_last_present_vcount = vc_resume;
}

static void psp_gu_wait_power_quiesce(void)
{
    if (!s_gu_initialized) return;
    /* Yield CPU from callbacks thread (prio 0x11) so main (prio 0x20) finishes its
       active/stalled GE display list before scePower suspends GE hardware. */
    for (unsigned i = 0u; i < 60u; ++i)
    {
        if (s_gu_power_quiesced && !s_gu_list_open && !s_async_present.ge_pending)
        {
            return;
        }
        sceKernelDelayThread(2000u);
    }
}
static PspGuFrameStats s_last_stats;
static uint32_t s_total_frames = 0;
static uint32_t s_cull_epoch = 1;
static bool s_render_profile = false;
static bool s_static_world_scope = false;
static bool s_perf_sample = false;

// Redundant GU state-change filter (reset on frame/camera/midframe flush)
static bool s_gu_blend_valid = false;
static bool s_gu_blend_enabled = false;
static uint32_t s_gu_blend_key = 0;
static int s_gu_tex_mode_key = -1;
static int s_gu_clut_mode_mask = -1;
static int s_gu_tex_wrap_key = -1;
static int s_gu_tex_filter_min = -1;
static int s_gu_tex_filter_mag = -1;
static bool s_bound_filter_valid = false;
static bool s_gu_tex_lod_configured = false;
static int s_gu_depth_mode = -1;
static int s_gu_shade_state = -1;
static int s_gu_dither_state = -1;
static uint32_t s_gu_pixel_mask = 0u;
static int s_mipmap_mode = PSP_MIP_TRILINEAR;
static bool s_vram_mips_enabled = true;

inline void reset_gu_state_cache()
{
    s_gu_blend_valid = false;
    s_gu_blend_enabled = false;
    s_gu_blend_key = 0;
    s_gu_tex_mode_key = -1;
    s_gu_clut_mode_mask = -1;
    s_gu_tex_wrap_key = -1;
    s_gu_tex_filter_min = -1;
    s_gu_tex_filter_mag = -1;
    s_bound_filter_valid = false;
    s_gu_tex_lod_configured = false;
    s_gu_depth_mode = -1;
    s_gu_shade_state = -1;
    s_gu_dither_state = -1;
    s_applied_fog_enabled = -1;
    s_applied_fog_near = -1.0f;
    s_applied_fog_far = -1.0f;
    s_applied_fog_abgr = 0xFFFFFFFFu;
}

static inline void apply_gu_dither_state(bool enable)
{
    const int want = enable ? 1 : 0;
    if (s_gu_dither_state == want) return;
    if (enable) sceGuEnable(GU_DITHER);
    else sceGuDisable(GU_DITHER);
    s_gu_dither_state = want;
}

static inline void apply_gu_depth_state()
{
    const int mode = psp_gu_depth_mode(
        s_render_states[rwRENDERSTATEZTESTENABLE] != NULL,
        s_render_states[rwRENDERSTATEZWRITEENABLE] != NULL);
    if (s_gu_depth_mode == mode) return;
    if (psp_gu_depth_needs_test(mode))
    {
        sceGuEnable(GU_DEPTH_TEST);
        sceGuDepthFunc(psp_gu_depth_uses_always(mode) ? GU_ALWAYS : GU_GEQUAL);
    }
    else
    {
        sceGuDisable(GU_DEPTH_TEST);
    }
    sceGuDepthMask(psp_gu_depth_mask_disable_write(mode) ? GU_TRUE : GU_FALSE);
    s_gu_depth_mode = mode;
}

inline void bump_cull_epoch()
{
    if (++s_cull_epoch == 0u) s_cull_epoch = 1u;
}

// Im3D active state
static RwIm3DVertex* s_im3d_verts = NULL;
static RwUInt32 s_im3d_count = 0;
static RwMatrix s_im3d_ltm;
static bool s_im3d_has_ltm = false;
static RwUInt32 s_im3d_flags = 0;

void set_identity_rwmat(RwMatrix* m)
{
    if (!m) return;
    memset(m, 0, sizeof(*m));
    m->right.x = 1.0f;
    m->up.y = 1.0f;
    m->at.z = 1.0f;
}

void rwmat_to_psp(const RwMatrix* src, ScePspFMatrix4* dst)
{
    dst->x.x = src->right.x; dst->x.y = src->right.y; dst->x.z = src->right.z; dst->x.w = 0.0f;
    dst->y.x = src->up.x;    dst->y.y = src->up.y;    dst->y.z = src->up.z;    dst->y.w = 0.0f;
    dst->z.x = src->at.x;    dst->z.y = src->at.y;    dst->z.z = src->at.z;    dst->z.w = 0.0f;
    dst->w.x = src->pos.x;   dst->w.y = src->pos.y;   dst->w.z = src->pos.z;   dst->w.w = 1.0f;
}

inline bool is_identity_rwmat(const RwMatrix* m)
{
    if (!m) return true;
    if (m->pos.x == 0.0f && m->pos.y == 0.0f && m->pos.z == 0.0f &&
        m->right.x == 1.0f && m->right.y == 0.0f && m->right.z == 0.0f &&
        m->up.x == 0.0f && m->up.y == 1.0f && m->up.z == 0.0f &&
        m->at.x == 0.0f && m->at.y == 0.0f && m->at.z == 1.0f)
    {
        return true;
    }
    if (m->pos.x != 0.0f || m->pos.y != 0.0f || m->pos.z != 0.0f) return false;
    return fabsf(m->right.x - 1.0f) < 1e-4f && fabsf(m->right.y) < 1e-4f && fabsf(m->right.z) < 1e-4f &&
           fabsf(m->up.x) < 1e-4f && fabsf(m->up.y - 1.0f) < 1e-4f && fabsf(m->up.z) < 1e-4f &&
           fabsf(m->at.x) < 1e-4f && fabsf(m->at.y) < 1e-4f && fabsf(m->at.z - 1.0f) < 1e-4f;
}

inline void ensure_cam_origin_model()
{
    if (s_model_state != PSP_MODEL_CAM_ORIGIN)
    {
        psp_ge_emit_model_matrix(&kIdentGeMat.x.x);
        s_model_state = PSP_MODEL_CAM_ORIGIN;
    }
}

inline void ensure_world_model()
{
    if (s_model_state != PSP_MODEL_WORLD)
    {
        psp_ge_emit_model_matrix(&s_world_model_mat.x.x);
        s_model_state = PSP_MODEL_WORLD;
    }
}

inline void ensure_world_anchor_model(float ax, float ay, float az)
{
    if (s_model_state != PSP_MODEL_WORLD_ANCHOR ||
        s_world_anchor_x != ax || s_world_anchor_y != ay || s_world_anchor_z != az)
    {
        ScePspFMatrix4 m;
        psp_make_world_anchor_mat(s_cam_pos, ax, ay, az, m);
        psp_ge_emit_model_matrix(&m.x.x);
        s_world_anchor_x = ax;
        s_world_anchor_y = ay;
        s_world_anchor_z = az;
        s_model_state = PSP_MODEL_WORLD_ANCHOR;
    }
}

inline void ensure_static_world_model(const float* world_anchor)
{
    if (world_anchor)
        ensure_world_anchor_model(world_anchor[0], world_anchor[1], world_anchor[2]);
    else
        ensure_world_model();
}

bool is_screen_camera(const RwCamera* cam)
{
    if (!cam || !cam->frameBuffer) return false;
    return RwRasterGetType(cam->frameBuffer) == rwRASTERTYPECAMERA &&
           cam->frameBuffer->width >= 320 && cam->frameBuffer->height >= 200;
}

bool is_texture_camera(const RwCamera* cam)
{
    return cam && cam->frameBuffer &&
        RwRasterGetType(cam->frameBuffer) == rwRASTERTYPECAMERATEXTURE;
}

inline bool gu_is_main_cam_active()
{
    return s_in_frame && s_offscreen_cam_depth == 0 && s_active_cam != NULL;
}

int rw_blend_to_gu(RwBlendFunction fn, bool is_src)
{
    return psp_rw_blend_to_gu((int)fn, is_src);
}

static uint8_t s_frozen_2pass_phase = 0u;

void apply_blend_state()
{
    if (!gu_is_main_cam_active()) return;
    RwRaster* eff_raster = s_rs_raster_dirty ? s_pending_rs_raster : s_bound_raster;
    bool alpha_en = s_render_states[rwRENDERSTATEVERTEXALPHAENABLE] != NULL ||
        (eff_raster && ((PspRasterWrap*)eff_raster)->has_alpha);
    RwBlendFunction src_fn = (RwBlendFunction)(uintptr_t)s_render_states[rwRENDERSTATESRCBLEND];
    RwBlendFunction dst_fn = (RwBlendFunction)(uintptr_t)s_render_states[rwRENDERSTATEDESTBLEND];
    if (__builtin_expect(s_frozen_2pass_phase != 0u, 0))
    {
        if (s_frozen_2pass_phase == 1u)
        {
            alpha_en = false;
        }
        else
        {
            alpha_en = true;
            src_fn = rwBLENDSRCALPHA;
            dst_fn = rwBLENDINVSRCALPHA;
        }
    }
    if (!alpha_en)
    {
        if (!s_gu_blend_valid || s_gu_blend_enabled)
        {
            sceGuDisable(GU_BLEND);
            s_gu_blend_valid = true;
            s_gu_blend_enabled = false;
        }
        apply_gu_dither_state(true);
        sync_fog_for_blend(false);
        return;
    }
    if (src_fn == rwBLENDNABLEND) src_fn = rwBLENDSRCALPHA;
    if (dst_fn == rwBLENDNABLEND) dst_fn = rwBLENDINVSRCALPHA;

    const PspResolvedBlend rb = psp_resolve_rw_blend((int)src_fn, (int)dst_fn);
    const int src_gu = rb.src_gu;
    const int dst_gu = rb.dst_gu;
    const unsigned int src_fix = rb.src_fix;
    const unsigned int dst_fix = rb.dst_fix;

    const uint32_t key = ((uint32_t)src_gu & 0xFFu) | (((uint32_t)dst_gu & 0xFFu) << 8) |
                         (src_fix ? 0x10000u : 0u) | (dst_fix ? 0x20000u : 0u);
    if (!s_gu_blend_valid || !s_gu_blend_enabled)
    {
        sceGuEnable(GU_BLEND);
    }
    if (!s_gu_blend_valid || !s_gu_blend_enabled || s_gu_blend_key != key)
    {
        sceGuBlendFunc(GU_ADD, src_gu, dst_gu, src_fix, dst_fix);
        s_gu_blend_key = key;
    }
    s_gu_blend_valid = true;
    s_gu_blend_enabled = true;
    apply_gu_dither_state(!psp_blend_disables_dither((int)src_fn, (int)dst_fn));
    sync_fog_for_blend(dst_fn == rwBLENDONE);
}

void reapply_uv_xform_hw() __attribute__((noinline));
void reapply_uv_xform_hw()
{
    if (!s_uv_xform_active)
    {
        sceGuTexMapMode(GU_TEXTURE_COORDS, 0, 0);
        psp_ge_emit_tex_q16_fast(s_gu_tex_q16_active);
        return;
    }
    if (s_uv_use_matrix)
    {
        psp_ge_emit_tex_q16_fast(false);
        sceGuTexMapMode(GU_TEXTURE_MATRIX, 0, 0);
        sceGuTexProjMapMode(GU_UV);
        if (s_gu_tex_q16_active)
        {
            ScePspFMatrix4 qmat __attribute__((aligned(16))) = s_uv_mat;
            const float s = PSP_GU_GLOBAL_UV16_SCALE;
            const float o = PSP_GU_GLOBAL_UV16_OFFSET;
            qmat.x.x *= s; qmat.x.y *= s;
            qmat.y.x *= s; qmat.y.y *= s;
            qmat.w.x += o * (s_uv_mat.x.x + s_uv_mat.y.x);
            qmat.w.y += o * (s_uv_mat.x.y + s_uv_mat.y.y);
            sceGuSetMatrix(GU_TEXTURE, &qmat);
        }
        else
        {
            sceGuSetMatrix(GU_TEXTURE, &s_uv_mat);
        }
    }
    else
    {
        sceGuTexMapMode(GU_TEXTURE_COORDS, 0, 0);
        if (s_gu_tex_q16_active)
        {
            const float s = PSP_GU_GLOBAL_UV16_SCALE;
            const float o = PSP_GU_GLOBAL_UV16_OFFSET;
            psp_ge_emit_tex_scale_offset_fast(s_uv_sx * s, s_uv_sy * s,
                                              s_uv_tx + o * s_uv_sx, s_uv_ty + o * s_uv_sy);
        }
        else
        {
            psp_ge_emit_tex_scale_offset_fast(s_uv_sx, s_uv_sy, s_uv_tx, s_uv_ty);
        }
    }
}

__attribute__((noinline))
static void set_gu_tex_q16_slow(bool enable)
{
    s_gu_tex_q16_active = enable;
    if (__builtin_expect(!s_uv_xform_active, 1))
    {
        psp_ge_emit_tex_q16_fast(enable);
        return;
    }
    reapply_uv_xform_hw();
}

static inline void set_gu_tex_q16(bool enable)
{
    if (__builtin_expect(s_gu_tex_q16_active != enable, 0))
        set_gu_tex_q16_slow(enable);
}

static inline void ensure_tex_uv_f32()
{
    if (__builtin_expect(s_gu_tex_q16_active, 0))
        set_gu_tex_q16_slow(false);
}

void set_uv_xform(const float rot0[2], const float rot1[2], const float trans[2], const float scale[2])
{
    float sx = (fabsf(scale[0]) > 1e-5f) ? scale[0] : 1.0f;
    float sy = (fabsf(scale[1]) > 1e-5f) ? scale[1] : 1.0f;
    float tx = trans[0];
    float ty = trans[1];
    bool has_rot = (fabsf(rot0[1]) > 1e-4f || fabsf(rot1[0]) > 1e-4f ||
                    fabsf(rot0[0] - 1.0f) > 1e-4f || fabsf(rot1[1] - 1.0f) > 1e-4f);
    s_uv_xform_active = true;
    s_uv_use_matrix = has_rot;
    s_uv_sx = sx;
    s_uv_sy = sy;
    s_uv_tx = tx;
    s_uv_ty = ty;
    if (has_rot)
    {
        memset(&s_uv_mat, 0, sizeof(s_uv_mat));
        s_uv_mat.x.x = rot0[0] * sx;
        s_uv_mat.x.y = rot1[0] * sy;
        s_uv_mat.y.x = rot0[1] * sx;
        s_uv_mat.y.y = rot1[1] * sy;
        s_uv_mat.z.z = 1.0f;
        s_uv_mat.w.x = tx;
        s_uv_mat.w.y = ty;
        s_uv_mat.w.w = 1.0f;
    }
    reapply_uv_xform_hw();
}

void reset_uv_xform()
{
    if (!s_uv_xform_active) return;
    s_uv_xform_active = false;
    s_uv_use_matrix = false;
    s_uv_sx = 1.0f;
    s_uv_sy = 1.0f;
    s_uv_tx = 0.0f;
    s_uv_ty = 0.0f;
    reapply_uv_xform_hw();
}

#if defined(PSP)
#define PSP_HOT_SKIN_SECTION __attribute__((section(".text.hot_skin")))
#else
#define PSP_HOT_SKIN_SECTION
#endif

__attribute__((noinline, cold, optimize("Os")))
static bool vram_cache_upload_raster(PspRasterWrap* rw, const RwRaster* raster, int max_mip,
                                     const void*& tex_src, bool& mips_in_vram)
{
    const uint32_t l0_bytes = psp_mipmap_level0_bytes(
        (uint32_t)raster->width, (uint32_t)raster->height,
        rw->mip_count, rw->gu_psm, rw->pixel_bytes);
    if (l0_bytes == 0) return false;

    ++s_vram_total_misses;
    const uint32_t max_item = (s_vram_cache.budget >= 512u * 1024u)
        ? (s_vram_cache.budget / 4u)
        : 65536u;
    // Protect VRAM headroom (e.g. HB01 near 1760 KiB) from eviction pressure when
    // runtime alpha mipmaps are active: above 1536 KiB used, upload TBP0 only and
    // keep mip1+2 in main RAM (0 extra evictions).
    const bool keep_alpha_mips_in_ram =
        (rw->has_alpha != 0u) && (rw->mip_count > 1u) &&
        (s_vram_cache.used_bytes >= 1536u * 1024u);
    const bool allow_vram_mips = s_vram_mips_enabled && !keep_alpha_mips_in_ram;
    const uint32_t chain_bytes = allow_vram_mips
        ? psp_mipmap_vram_chain_bytes(
            (uint32_t)raster->width, (uint32_t)raster->height,
            rw->mip_count, max_mip, rw->gu_psm, rw->pixel_bytes)
        : l0_bytes;
    // Prefer uploading the full TBP0+1+2 mip chain into EDRAM VRAM when enabled;
    // gracefully fall back to TBP0-only if tight or disabled via vram-mips-off.txt.
    uint32_t try_bytes = (allow_vram_mips && max_mip > 0 && chain_bytes > l0_bytes && chain_bytes <= max_item)
        ? chain_bytes : l0_bytes;
    bool try_with_mips = (allow_vram_mips && try_bytes == chain_bytes && chain_bytes > l0_bytes);
    if (try_bytes > max_item)
    {
        ++s_vram_total_oversized;
        return false;
    }

    uint32_t voff = 0;
    bool got = s_vram_cache.allocate(try_bytes, &rw->vram_pixels, voff, s_vram_retry_cache);
    if (!got && try_with_mips && l0_bytes <= max_item)
    {
        try_bytes = l0_bytes;
        try_with_mips = false;
        got = s_vram_cache.allocate(try_bytes, &rw->vram_pixels, voff, s_vram_retry_cache);
    }
    if (!got) return false;

    uint8_t* dst = s_vram_base + voff;
    memcpy((void*)((uintptr_t)dst | 0x40000000u), raster->cpPixels, try_bytes);
    s_cur_stats.texture_upload_bytes += try_bytes;
    rw->vram_pixels = dst;
    rw->vram_gen = s_vram_cache.fence_epoch;
    rw->vram_has_mips = try_with_mips ? 1u : 0u;
    rw->vram_block_idx = 0xFFFFu;
    tex_src = dst;
    mips_in_vram = try_with_mips;
    return true;
}

void bind_psp_raster(RwRaster* raster, uint32_t filter_addr)
{
    if (!gu_is_main_cam_active()) return;
    clear_pending_rs_raster();
    if (!raster)
    {
        if (s_tex_enabled)
        {
            sceGuDisable(GU_TEXTURE_2D);
            s_tex_enabled = false;
        }
        s_bound_raster = NULL;
        s_bound_filter_addr = 0xFFFFFFFFu;
        s_bound_palette = NULL;
        s_bound_unbacked_raster = false;
        s_bound_in_vram = false;
        apply_blend_state();
        return;
    }
    if (!raster->cpPixels || raster->width <= 0 || raster->height <= 0)
    {
        if (s_tex_enabled)
        {
            sceGuDisable(GU_TEXTURE_2D);
            s_tex_enabled = false;
        }
        s_bound_raster = NULL;
        s_bound_filter_addr = 0xFFFFFFFFu;
        s_bound_palette = NULL;
        s_bound_unbacked_raster = true;
        s_bound_in_vram = false;
        apply_blend_state();
        return;
    }
    s_bound_unbacked_raster = false;

    PspRasterWrap* rw = (PspRasterWrap*)raster;
    int psm = (int)rw->gu_psm;
    if (psm < GU_PSM_5650 || psm > GU_PSM_T8)
    {
        if (s_tex_enabled)
        {
            sceGuDisable(GU_TEXTURE_2D);
            s_tex_enabled = false;
        }
        s_bound_raster = NULL;
        s_bound_filter_addr = 0xFFFFFFFFu;
        s_bound_palette = NULL;
        s_bound_in_vram = false;
        return;
    }

    const int max_mip = psp_mipmap_effective_max_mip(s_mipmap_mode, rw->mip_count);
    const int want_min = psp_mipmap_min_filter(
        s_mipmap_mode, max_mip, GU_LINEAR, GU_LINEAR_MIPMAP_NEAREST, GU_LINEAR_MIPMAP_LINEAR);
    if (s_tex_enabled && s_gu_tex_filter_min == want_min && s_gu_tex_filter_mag == GU_LINEAR &&
        raster == s_bound_raster && filter_addr == s_bound_filter_addr &&
        raster->palette == s_bound_palette)
    {
        return;
    }

    const uint64_t profile_start = s_render_profile && s_total_frames % 30u == 0 ?
        platform_time_us() : 0;
    if (!s_tex_enabled)
    {
        sceGuEnable(GU_TEXTURE_2D);
        sceGuTexFunc(GU_TFX_MODULATE, GU_TCC_RGBA);
        reapply_uv_xform_hw();
        s_tex_enabled = true;
    }

    const bool prev_eff_alpha = (s_bound_raster && ((PspRasterWrap*)s_bound_raster)->has_alpha != 0u);
    bool emit_ok = true;
    if (psm == GU_PSM_T4 && raster->palette)
    {
        if (raster->palette != s_bound_palette)
        {
            const bool set_cmode = (s_gu_clut_mode_mask != 0x0F);
            emit_ok = psp_ge_emit_clut_fast(set_cmode, 0x0Fu, 2u, raster->palette);
            if (emit_ok)
            {
                if (set_cmode) s_gu_clut_mode_mask = 0x0F;
                s_bound_palette = raster->palette;
            }
        }
    }
    else if (psm == GU_PSM_T8 && raster->palette)
    {
        if (raster->palette != s_bound_palette)
        {
            const bool set_cmode = (s_gu_clut_mode_mask != 0xFF);
            emit_ok = psp_ge_emit_clut_fast(set_cmode, 0xFFu, 32u, raster->palette);
            if (emit_ok)
            {
                if (set_cmode) s_gu_clut_mode_mask = 0xFF;
                s_bound_palette = raster->palette;
            }
        }
    }

    if (raster != s_bound_raster)
    {
        ++s_cur_stats.texture_binds;
        s_cur_stats.mip_binds += max_mip != 0;

        const void* tex_src = raster->cpPixels;
        bool in_vram = false;
        bool mips_in_vram = false;
        if (s_vram_base && !s_profile_vram_bypass &&
            raster->cType != rwRASTERTYPECAMERATEXTURE)
        {
            if (rw->vram_pixels)
            {
                if (rw->vram_gen != s_vram_cache.fence_epoch)
                {
                    s_vram_cache.touch_offset_hint((uint32_t)((const uint8_t*)rw->vram_pixels - s_vram_base),
                                                   rw->vram_block_idx);
                    rw->vram_gen = s_vram_cache.fence_epoch;
                }
                tex_src = rw->vram_pixels;
                in_vram = true;
                mips_in_vram = (rw->vram_has_mips != 0u);
                ++s_vram_total_hits;
            }
            else
            {
                in_vram = vram_cache_upload_raster(rw, raster, max_mip, tex_src, mips_in_vram);
            }
        }
        s_bound_in_vram = in_vram;

        const int mode_key = (psm << 4) | (max_mip << 1) | (rw->swizzled ? 1 : 0);
        const bool set_mode = (mode_key != s_gu_tex_mode_key);
        if (max_mip && !s_gu_tex_lod_configured)
        {
            sceGuTexLevelMode(GU_TEXTURE_SLOPE, PSP_MIP_SLOPE_BIAS);
            sceGuTexSlope(PSP_MIP_TEX_SLOPE);
            s_gu_tex_lod_configured = true;
        }
        const bool img_ok = psp_ge_emit_tex_images_fast(
            set_mode, (uint8_t)psm, (uint8_t)max_mip, rw->swizzled ? 1u : 0u,
            (uint16_t)raster->width, (uint16_t)raster->height,
            tex_src, (max_mip > 0 && !mips_in_vram) ? raster->cpPixels : NULL);
        if (img_ok)
        {
            if (set_mode) s_gu_tex_mode_key = mode_key;
            s_bound_raster = raster;
        }
        else
        {
            emit_ok = false;
        }
    }

    const bool set_filter = (s_gu_tex_filter_min != want_min || s_gu_tex_filter_mag != GU_LINEAR);
    bool set_wrap = false;
    int wrap_u = GU_REPEAT, wrap_v = GU_REPEAT, wrap_key = 0;
    if (filter_addr != s_bound_filter_addr)
    {
        uint32_t addr_u = (filter_addr >> 8) & 0x0Fu;
        uint32_t addr_v = (filter_addr >> 12) & 0x0Fu;
        wrap_u = (addr_u == 3u) ? GU_CLAMP : GU_REPEAT;
        wrap_v = (addr_v == 3u) ? GU_CLAMP : GU_REPEAT;
        wrap_key = (wrap_u << 1) | wrap_v;
        set_wrap = (wrap_key != s_gu_tex_wrap_key);
    }
    if (set_filter || set_wrap)
    {
        if (psp_ge_emit_tex_filter_wrap_fast(set_filter, (uint8_t)want_min, (uint8_t)GU_LINEAR,
                                             set_wrap, (uint8_t)wrap_u, (uint8_t)wrap_v))
        {
            if (set_filter) { s_gu_tex_filter_min = want_min; s_gu_tex_filter_mag = GU_LINEAR; }
            if (set_wrap) { s_gu_tex_wrap_key = wrap_key; }
            s_bound_filter_addr = filter_addr;
        }
        else
        {
            emit_ok = false;
        }
    }
    else if (filter_addr != s_bound_filter_addr)
    {
        s_bound_filter_addr = filter_addr;
    }
    if (__builtin_expect(!emit_ok, 0))
    {
        s_bound_raster = NULL;
        s_bound_palette = NULL;
        s_bound_filter_addr = 0xFFFFFFFFu;
        s_gu_tex_mode_key = -1;
        s_gu_clut_mode_mask = -1;
        s_gu_tex_wrap_key = -1;
        s_gu_tex_filter_min = -1;
        s_gu_tex_filter_mag = -1;
    }
    s_bound_filter_valid = true;
    const bool new_eff_alpha = (rw->has_alpha != 0u);
    if (!s_gu_blend_valid || new_eff_alpha != prev_eff_alpha)
    {
        apply_blend_state();
    }
    if (profile_start) s_cur_stats.texture_bind_us += (uint32_t)(platform_time_us() - profile_start);
}

static inline void bind_psp_raster_fast(RwRaster* raster, uint32_t filter_addr)
{
    if (__builtin_expect(s_tex_enabled && !s_rs_raster_dirty && s_bound_filter_valid &&
                         raster != NULL && raster == s_bound_raster &&
                         filter_addr == s_bound_filter_addr &&
                         raster->palette == s_bound_palette, 1))
    {
        return;
    }
    bind_psp_raster(raster, filter_addr);
}

inline void flush_pending_rs_raster()
{
    if (!s_rs_raster_dirty) return;
    RwRaster* r = s_pending_rs_raster;
    uint32_t faddr = s_pending_rs_filter_addr;
    clear_pending_rs_raster();
    bind_psp_raster(r, faddr);
}

inline void init_hw_modulate_state()
{
    sceGuDisable(GU_LIGHTING);
    sceGuDisable(GU_LIGHT0);
    sceGuDisable(GU_LIGHT1);
    sceGuDisable(GU_LIGHT2);
    sceGuDisable(GU_LIGHT3);
    sceGuLightMode(GU_SINGLE_COLOR);
    sceGuColorMaterial(GU_AMBIENT);
    sceGuModelColor(0x00000000u, 0xFFFFFFFFu, 0x00000000u, 0x00000000u);
    sceGuAmbient(0xFFFFFFFFu);
    s_hw_mod_enabled = false;
    s_hw_mod_abgr = 0xFFFFFFFFu;
}

__attribute__((noinline))
static const RwRGBA* resolve_inst_mod_color_slow(const RwRGBA* mcol, RwRGBA& scratch)
{
    uint8_t r = mcol ? mcol->red : 255u;
    uint8_t g = mcol ? mcol->green : 255u;
    uint8_t b = mcol ? mcol->blue : 255u;
    uint8_t a = mcol ? mcol->alpha : 255u;
    if (s_inst_mod.has_rgb)
    {
        float rf = (float)r * s_inst_mod.rm;
        float gf = (float)g * s_inst_mod.gm;
        float bf = (float)b * s_inst_mod.bm;
        if (rf < 0.0f) rf = 0.0f; else if (rf > 255.0f) rf = 255.0f;
        if (gf < 0.0f) gf = 0.0f; else if (gf > 255.0f) gf = 255.0f;
        if (bf < 0.0f) bf = 0.0f; else if (bf > 255.0f) bf = 255.0f;
        r = (uint8_t)rf;
        g = (uint8_t)gf;
        b = (uint8_t)bf;
    }
    if (s_inst_mod.has_alpha)
    {
        a = s_inst_mod.alpha;
    }
    scratch.red = r;
    scratch.green = g;
    scratch.blue = b;
    scratch.alpha = a;
    return &scratch;
}

inline const RwRGBA* resolve_inst_mod_color(const RwRGBA* mcol, RwRGBA& scratch)
{
    if (__builtin_expect(!s_inst_mod.active, 1)) return mcol;
    return resolve_inst_mod_color_slow(mcol, scratch);
}

inline void disable_hw_modulate()
{
    if (s_hw_mod_enabled)
    {
        sceGuDisable(GU_LIGHTING);
        s_hw_mod_enabled = false;
    }
}

__attribute__((noinline))
static void set_hw_modulate_slow(const RwRGBA* mcol)
{
    RwRGBA tmp;
    const RwRGBA* eff = resolve_inst_mod_color(mcol, tmp);
    if (!eff || (eff->red == 255 && eff->green == 255 && eff->blue == 255 && eff->alpha == 255))
    {
        disable_hw_modulate();
        return;
    }
    const uint32_t abgr = (uint32_t)eff->red |
                          ((uint32_t)eff->green << 8) |
                          ((uint32_t)eff->blue << 16) |
                          ((uint32_t)eff->alpha << 24);
    if (!s_hw_mod_enabled)
    {
        sceGuEnable(GU_LIGHTING);
        s_hw_mod_enabled = true;
    }
    if (s_hw_mod_abgr != abgr)
    {
        sceGuAmbient(abgr);
        s_hw_mod_abgr = abgr;
    }
}

inline void set_hw_modulate(const RwRGBA* mcol)
{
    if (__builtin_expect(!s_inst_mod.active &&
        (!mcol || (mcol->red == 255 && mcol->green == 255 && mcol->blue == 255 && mcol->alpha == 255)), 1))
    {
        if (__builtin_expect(s_hw_mod_enabled, 0)) disable_hw_modulate();
        return;
    }
    set_hw_modulate_slow(mcol);
}

extern "C" void psp_gu_set_instance_mod(float rm, float gm, float bm, unsigned char alpha,
                                        int has_rgb, int has_alpha)
{
    if (!has_rgb && !has_alpha)
    {
        s_inst_mod.active = false;
        s_inst_mod.has_rgb = false;
        s_inst_mod.has_alpha = false;
        return;
    }
    s_inst_mod.active = true;
    s_inst_mod.has_rgb = (has_rgb != 0);
    s_inst_mod.has_alpha = (has_alpha != 0);
    s_inst_mod.rm = rm;
    s_inst_mod.gm = gm;
    s_inst_mod.bm = bm;
    s_inst_mod.alpha = (uint8_t)alpha;
}

extern "C" void psp_gu_clear_instance_mod(void)
{
    s_inst_mod.active = false;
    s_inst_mod.has_rgb = false;
    s_inst_mod.has_alpha = false;
}

extern "C" void psp_gu_clear_instance_alpha_mod(void)
{
    s_inst_mod.has_alpha = false;
    if (!s_inst_mod.has_rgb) s_inst_mod.active = false;
}

extern "C" void psp_gu_clear_instance_rgb_mod(void)
{
    s_inst_mod.has_rgb = false;
    if (!s_inst_mod.has_alpha) s_inst_mod.active = false;
}

void flush_gu_midframe()
{
    if (!s_gu_list_open) return;
    RwRaster* saved_raster = s_bound_raster;
    uint32_t saved_filter = s_bound_filter_addr;
    bool saved_tex = s_tex_enabled;
    bool saved_rs_dirty = s_rs_raster_dirty;
    RwRaster* saved_rs_raster = s_pending_rs_raster;
    uint32_t saved_rs_filter = s_pending_rs_filter_addr;
    int saved_cull = s_cull_mode;
    bool saved_hw_mod = s_hw_mod_enabled;
    uint32_t saved_hw_abgr = s_hw_mod_abgr;
    uint32_t saved_fbmsk = s_gu_pixel_mask;

    sceGuFinish();
    uint64_t t0 = platform_time_us();
    sceGuSync(GU_SYNC_FINISH, GU_SYNC_WHAT_DONE);
    s_cur_stats.gpu_wait_us += (uint32_t)(platform_time_us() - t0);
    s_vram_cache.on_ge_sync();
    s_cur_stats.midframe_flushes++;
    sceGuStart(GU_DIRECT, s_gu_list_ptr);
    // sceGuStart restores the screen framebuffer from GU's global swap state.
    // A scratch/list flush inside RTT or TripleBuffer must continue on its active target.
    if (s_rtt_raster)
        sceGuDrawBufferList(GU_PSM_5650, (void*)(uintptr_t)s_rtt_offset, RTT_STRIDE);
    else if (s_triple_buffer.enabled && s_screen_draw_buffer)
        sceGuDrawBufferList(GU_PSM_5650, s_screen_draw_buffer, PSP_BUF_STRIDE);
    sceGuDepthOffset(s_depth_offset);
    sceGuPixelMask(saved_fbmsk);
    s_gu_pixel_mask = saved_fbmsk;
    sceGuDisable(GU_TEXTURE_2D);
    s_clip_used = 0;
    s_im_used = 0;
    s_im3d_idx_used = 0;
    s_skin_vcache_frame = 0xFFFFFFFFu;
    s_skin_vcache_ptr = NULL;
    s_skin_cpu_vcache_frame = 0xFFFFFFFFu;
    s_bound_raster = NULL;
    s_bound_filter_addr = 0xFFFFFFFFu;
    s_bound_palette = NULL;
    s_bound_in_vram = false;
    s_tex_enabled = false;
    clear_pending_rs_raster();
    s_model_state = PSP_MODEL_CUSTOM;
    s_cull_mode = -1;
    invalidate_gu_bone_slots();
    reset_gu_state_cache();
    apply_gu_depth_state();

    init_hw_modulate_state();
    if (saved_hw_mod)
    {
        sceGuEnable(GU_LIGHTING);
        sceGuAmbient(saved_hw_abgr);
        s_hw_mod_enabled = true;
        s_hw_mod_abgr = saved_hw_abgr;
    }

    // Restore active texture and culling state so mid-mesh flushes never drop texturing.
    if (saved_cull == 1)
    {
        sceGuFrontFace(GU_CCW);
        sceGuEnable(GU_CULL_FACE);
        s_cull_mode = 1;
    }
    else if (saved_cull == 2)
    {
        sceGuFrontFace(GU_CW);
        sceGuEnable(GU_CULL_FACE);
        s_cull_mode = 2;
    }
    else if (saved_cull == 0)
    {
        sceGuDisable(GU_CULL_FACE);
        s_cull_mode = 0;
    }
    if (saved_tex && saved_raster)
    {
        bind_psp_raster(saved_raster, saved_filter != 0xFFFFFFFFu ? saved_filter : 0x00001102u);
    }
    if (saved_rs_dirty)
    {
        s_pending_rs_raster = saved_rs_raster;
        s_pending_rs_filter_addr = saved_rs_filter;
        s_rs_raster_dirty = true;
    }
    apply_blend_state();
    apply_fog_state();
    s_gu_tex_q16_active = false;
    reapply_uv_xform_hw();
}

void ensure_clip_space(size_t needed_verts)
{
    s_clip_used = (s_clip_used + 1u) & ~(size_t)1u;
#ifdef BFBB_GU_FLUSH_STRESS
    const size_t limit = 4096u;
#else
    const size_t limit = CLIP_SCRATCH_VERTS;
#endif
    if (s_clip_used + needed_verts > limit)
    {
        flush_gu_midframe();
    }
}

void ensure_im_space(size_t needed_verts)
{
    s_im_used = (s_im_used + 1u) & ~(size_t)1u;
#ifdef BFBB_GU_FLUSH_STRESS
    const size_t limit = 512u;
#else
    const size_t limit = IM_SCRATCH_VERTS;
#endif
    if (s_im_used + needed_verts > limit)
    {
        flush_gu_midframe();
    }
}

inline uint32_t div255_fast(uint32_t x)
{
    uint32_t t = x + 128u;
    return (t + (t >> 8)) >> 8;
}

inline uint32_t modulate_rgba(uint8_t vr, uint8_t vg, uint8_t vb, uint8_t va, const RwRGBA* mat_col)
{
    if (!mat_col)
    {
        return (uint32_t)vr | ((uint32_t)vg << 8) | ((uint32_t)vb << 16) | ((uint32_t)va << 24);
    }
    uint32_t r = div255_fast((uint32_t)vr * (uint32_t)mat_col->red);
    uint32_t g = div255_fast((uint32_t)vg * (uint32_t)mat_col->green);
    uint32_t b = div255_fast((uint32_t)vb * (uint32_t)mat_col->blue);
    uint32_t a = div255_fast((uint32_t)va * (uint32_t)mat_col->alpha);
    return r | (g << 8) | (b << 16) | (a << 24);
}

void compute_rw_frustum_planes(RwCamera* cam, const RwMatrix* cam_ltm, float tan_x, float tan_y, float near_z, float far_z)
{
    const float eye[3] = { cam_ltm->pos.x, cam_ltm->pos.y, cam_ltm->pos.z };
    const float basis[9] = {
        cam_ltm->right.x, cam_ltm->right.y, cam_ltm->right.z,
        cam_ltm->up.x,    cam_ltm->up.y,    cam_ltm->up.z,
        cam_ltm->at.x,    cam_ltm->at.y,    cam_ltm->at.z
    };

    // Slightly wider clip planes (1.05x) for CPU clipping, plus normalized 8.0x X / 14.0x Y
    // guardband planes (safely inside PSP GE 8.53x X / 15.05x Y hardware guardband; hardware also
    // clips far Z) so only near-plane straddlers and huge off-screen polys hit CPU clipping.
    bf_camera_basis_planes(s_clip_planes, eye, basis, tan_x * 1.05f, tan_y * 1.05f, near_z, far_z);
    bf_camera_basis_planes(s_guard_planes, eye, basis, tan_x * 8.0f, tan_y * 14.0f, near_z, far_z * 2.0f);
    for (int i = 0; i < 6; ++i)
    {
        BfPlane& gp = s_guard_planes[i];
        float len = sqrtf(gp.x * gp.x + gp.y * gp.y + gp.z * gp.z);
        if (len > 1e-6f)
        {
            float inv = 1.0f / len;
            gp.x *= inv;
            gp.y *= inv;
            gp.z *= inv;
            gp.d *= inv;
        }
        s_fast_clip_planes[i].x = s_clip_planes[i].x;
        s_fast_clip_planes[i].y = s_clip_planes[i].y;
        s_fast_clip_planes[i].z = s_clip_planes[i].z;
        s_fast_clip_planes[i].d = s_clip_planes[i].d;
        s_fast_clip_planes[i].ax = fabsf(s_clip_planes[i].x);
        s_fast_clip_planes[i].ay = fabsf(s_clip_planes[i].y);
        s_fast_clip_planes[i].az = fabsf(s_clip_planes[i].z);

        s_fast_guard_planes[i].x = gp.x;
        s_fast_guard_planes[i].y = gp.y;
        s_fast_guard_planes[i].z = gp.z;
        s_fast_guard_planes[i].d = gp.d;
        s_fast_guard_planes[i].ax = fabsf(gp.x);
        s_fast_guard_planes[i].ay = fabsf(gp.y);
        s_fast_guard_planes[i].az = fabsf(gp.z);
    }
    psp_pack_simd_plane4(s_simd_clip_planes, s_fast_clip_planes);
    psp_pack_simd_plane4(s_simd_guard_planes, s_fast_guard_planes);
    s_clip_planes_valid = true;

    // Populate RenderWare frustumPlanes[0..5] (used by iCameraFrustumPlanes / iModelCull):
    // 0: far, 1: near, 2: left, 3: top, 4: right, 5: bottom.
    // Note RW convention: plane dot(normal, p) - distance <= 0 is inside; normal points OUTWARD.
    // Our BfPlane has dot(n, p) + d >= 0 inside (inward normal), so negate and normalize.
    static const int kMap[6] = { 1, 0, 2, 5, 3, 4 };
    for (int i = 0; i < 6; ++i)
    {
        const BfPlane& bp = s_clip_planes[kMap[i]];
        float len = sqrtf(bp.x * bp.x + bp.y * bp.y + bp.z * bp.z);
        float inv = (len > 1e-6f) ? (-1.0f / len) : 0.0f;
        RwPlane& rp = cam->frustumPlanes[i].plane;
        rp.normal.x = bp.x * inv;
        rp.normal.y = bp.y * inv;
        rp.normal.z = bp.z * inv;
        rp.distance = -bp.d * inv; // dot(outward_n, p) <= distance  <=>  dot(inward_n, p) + d >= 0
        cam->frustumPlanes[i].closestX = (rp.normal.x >= 0.0f) ? 0 : 1;
        cam->frustumPlanes[i].closestY = (rp.normal.y >= 0.0f) ? 0 : 1;
        cam->frustumPlanes[i].closestZ = (rp.normal.z >= 0.0f) ? 0 : 1;
    }
}

static void invalidate_fog_hw_cache()
{
    s_applied_fog_enabled = -1;
    s_applied_fog_near = -1.0f;
    s_applied_fog_far = -1.0f;
    s_applied_fog_abgr = 0xFFFFFFFFu;
}

static void apply_fog_state()
{
    const bool want_fog = s_draw_distance.active
        ? !s_distance_fog_suppressed
        : (s_render_states[rwRENDERSTATEFOGENABLE] != NULL);
    uint32_t c = s_draw_distance.active ? s_distance_fog_argb :
        (uint32_t)(uintptr_t)s_render_states[rwRENDERSTATEFOGCOLOR];
    // Additive blending (dst = ONE, e.g. GL01 lifeguard beams / GL03 sunbeams) must
    // fog toward black so dark outer cone edges stay invisible instead of adding fog
    // color onto the sky.
    uint32_t abgr = s_fog_additive_active ? 0u :
        ((c & 0xFF00FF00u) | ((c & 0x00FF0000u) >> 16) | ((c & 0x000000FFu) << 16));
    float near_f = s_draw_distance.active ? PspDrawDistance::fog_near(s_draw_distance.far_z) : (s_active_cam ? s_active_cam->fogPlane : 10.0f);
    float far_f = s_draw_distance.active ? PspDrawDistance::fog_far(s_draw_distance.far_z) : (s_active_cam ? s_active_cam->farPlane : 400.0f);
    if (s_applied_fog_near != near_f || s_applied_fog_far != far_f || s_applied_fog_abgr != abgr)
    {
        psp_ge_emit_fog_fast(near_f, far_f, abgr);
        s_applied_fog_near = near_f;
        s_applied_fog_far = far_f;
        s_applied_fog_abgr = abgr;
    }
    const int want_en = want_fog ? 1 : 0;
    if (s_applied_fog_enabled != want_en)
    {
        if (want_fog) sceGuEnable(GU_FOG);
        else sceGuDisable(GU_FOG);
        s_applied_fog_enabled = want_en;
    }
}

static void sync_fog_for_blend(bool additive)
{
    if (s_fog_additive_active == additive) return;
    s_fog_additive_active = additive;
    if (gu_is_main_cam_active()) apply_fog_state();
}

static void set_world_projection(float cull_far_z, float proj_far_z)
{
    RwMatrix ltm;
    set_identity_rwmat(&ltm);
    ltm.right = s_cam_right; ltm.up = s_cam_up; ltm.at = s_cam_at; ltm.pos = s_cam_pos;
    compute_rw_frustum_planes(s_active_cam, &ltm, s_cam_tan_x, s_cam_tan_y, s_active_near_z, cull_far_z);
    sceGumMatrixMode(GU_PROJECTION);
    sceGumLoadIdentity();
    sceGumPerspective(114.591559f * atanf(s_cam_tan_y), s_cam_tan_x / s_cam_tan_y, s_active_near_z, proj_far_z);
    sceGumUpdateMatrix();
    sceGumMatrixMode(GU_MODEL);
    if (s_rebegin_valid) s_rebegin_far_z = proj_far_z;
}

inline bool sphere_inside_distance_far(const RwSphere& sphere)
{
    if (!s_draw_distance.active || !s_active_cam) return true;
    const RwPlane& p = s_active_cam->frustumPlanes[0].plane;
    return p.normal.x * sphere.center.x + p.normal.y * sphere.center.y + p.normal.z * sphere.center.z - p.distance <= -sphere.radius;
}

inline bool csn_should_track_z()
{
    return s_csn_track_z &&
           (s_render_states[rwRENDERSTATEZTESTENABLE] != NULL) &&
           (s_render_states[rwRENDERSTATEZWRITEENABLE] != NULL);
}

inline void csn_record_z(float z)
{
    if (z < s_csn_cur_min_z) s_csn_cur_min_z = z;
}

__attribute__((noinline, cold, optimize("Os")))
static bool csn_track_local_aabb(const PspFastPlane& p0, float cx, float cy, float cz,
                                 float ex, float ey, float ez)
{
    if (!csn_should_track_z()) return true;
    const float dc = p0.x * cx + p0.y * cy + p0.z * cz + p0.d;
    const float dr = p0.ax * ex + p0.ay * ey + p0.az * ez;
    const float z_min = (dc - dr) + s_active_near_z;
    // Ignore room walls/floors/desks whose AABB overlaps or passes behind the camera:
    // return false when the AABB still extends into view (z_max > 0.05m) so the caller
    // can probe exact frustum-clipped triangles instead of letting near_z slice cover hills.
    if (z_min <= 0.12f)
    {
        const float z_max = (dc + dr) + s_active_near_z;
        return z_max <= 0.05f;
    }
    csn_record_z(z_min);
    return true;
}

__attribute__((noinline, cold, optimize("Os")))
static void csn_track_world_tris(const BfVertex* verts, uint32_t count)
{
    if (!csn_should_track_z() || !verts || count < 3u) return;
    const float cx = s_cam_pos.x, cy = s_cam_pos.y, cz = s_cam_pos.z;
    const float rx = s_cam_right.x, ry = s_cam_right.y, rz = s_cam_right.z;
    const float ux = s_cam_up.x,    uy = s_cam_up.y,    uz = s_cam_up.z;
    const float ax = s_cam_at.x,    ay = s_cam_at.y,    az = s_cam_at.z;
    const float tx = s_cam_tan_x,   ty = s_cam_tan_y;
    float best = s_csn_cur_min_z;
    const uint32_t aligned = count - (count % 3u);
    for (uint32_t i = 0; i < aligned; i += 3u)
    {
        PspCsnVec3 tri[3];
        for (int k = 0; k < 3; ++k)
        {
            const float dx = verts[i + (uint32_t)k].x - cx;
            const float dy = verts[i + (uint32_t)k].y - cy;
            const float dz = verts[i + (uint32_t)k].z - cz;
            tri[k].x = dx * rx + dy * ry + dz * rz;
            tri[k].y = dx * ux + dy * uy + dz * uz;
            tri[k].z = dx * ax + dy * ay + dz * az;
        }
        psp_csn_track_cam_triangle(tri[0], tri[1], tri[2], tx, ty, 0.05f, best);
        if (best <= 0.051f) break;
    }
    if (best < s_csn_cur_min_z) s_csn_cur_min_z = best;
}

__attribute__((noinline, cold, optimize("Os")))
static void csn_track_static_range(const PspStaticVertices& src, uint32_t v_off, uint32_t count,
                                   const RwMatrix* ltm, bool identity,
                                   const float* world_anchor = NULL)
{
    if (!csn_should_track_z() || count < 3u) return;
    const float ax_off = (identity && world_anchor) ? world_anchor[0] : 0.0f;
    const float ay_off = (identity && world_anchor) ? world_anchor[1] : 0.0f;
    const float az_off = (identity && world_anchor) ? world_anchor[2] : 0.0f;
    const float cx = s_cam_pos.x - ax_off, cy = s_cam_pos.y - ay_off, cz = s_cam_pos.z - az_off;
    const float rx = s_cam_right.x, ry = s_cam_right.y, rz = s_cam_right.z;
    const float ux = s_cam_up.x,    uy = s_cam_up.y,    uz = s_cam_up.z;
    const float ax = s_cam_at.x,    ay = s_cam_at.y,    az = s_cam_at.z;
    const float tx = s_cam_tan_x,   ty = s_cam_tan_y;
    const bool use_ltm = (!identity && ltm != NULL);
    const bool v24 = src.is_v24();
    float best = s_csn_cur_min_z;
    const uint32_t aligned = count - (count % 3u);
    for (uint32_t i = 0; i < aligned; i += 3u)
    {
        PspCsnVec3 tri[3];
        for (int k = 0; k < 3; ++k)
        {
            float wx, wy, wz;
            if (v24)
            {
                const PspGuVertex24& sv = src.v24(v_off + i + (uint32_t)k);
                wx = sv.x; wy = sv.y; wz = sv.z;
            }
            else
            {
                const PspGuVertex28& sv = src[v_off + i + (uint32_t)k];
                wx = sv.x; wy = sv.y; wz = sv.z;
            }
            if (use_ltm)
            {
                const float lx = wx, ly = wy, lz = wz;
                wx = lx * ltm->right.x + ly * ltm->up.x + lz * ltm->at.x + ltm->pos.x;
                wy = lx * ltm->right.y + ly * ltm->up.y + lz * ltm->at.y + ltm->pos.y;
                wz = lx * ltm->right.z + ly * ltm->up.z + lz * ltm->at.z + ltm->pos.z;
            }
            const float dx = wx - cx;
            const float dy = wy - cy;
            const float dz = wz - cz;
            tri[k].x = dx * rx + dy * ry + dz * rz;
            tri[k].y = dx * ux + dy * uy + dz * uz;
            tri[k].z = dx * ax + dy * ay + dz * az;
        }
        psp_csn_track_cam_triangle(tri[0], tri[1], tri[2], tx, ty, 0.05f, best);
        if (best <= 0.051f) break;
    }
    if (best < s_csn_cur_min_z) s_csn_cur_min_z = best;
}

inline void csn_track_world_sphere(const RwSphere& sph)
{
    if (!csn_should_track_z() || sph.radius <= 0.0f || sph.radius >= 2.5f) return;
    float dx = sph.center.x - s_cam_pos.x;
    float dy = sph.center.y - s_cam_pos.y;
    float dz = sph.center.z - s_cam_pos.z;
    float zc = dx * s_cam_at.x + dy * s_cam_at.y + dz * s_cam_at.z;
    float z_min = zc - sph.radius;
    if (z_min <= 0.10f) return;
    float xc = fabsf(dx * s_cam_right.x + dy * s_cam_right.y + dz * s_cam_right.z);
    float yc = fabsf(dx * s_cam_up.x + dy * s_cam_up.y + dz * s_cam_up.z);
    if (xc > zc * s_cam_tan_x + sph.radius || yc > zc * s_cam_tan_y + sph.radius) return;
    csn_record_z(z_min);
}

static void csn_track_skinned_verts(const BfVertex* verts, RwUInt32 num_verts)
{
    if (!csn_should_track_z() || !verts || num_verts == 0) return;
    const float cx = s_cam_pos.x, cy = s_cam_pos.y, cz = s_cam_pos.z;
    const float ax = s_cam_at.x,  ay = s_cam_at.y,  az = s_cam_at.z;
    const float rx = s_cam_right.x, ry = s_cam_right.y, rz = s_cam_right.z;
    const float ux = s_cam_up.x,  uy = s_cam_up.y,  uz = s_cam_up.z;
    const float tx = s_cam_tan_x, ty = s_cam_tan_y;
    float best = s_csn_cur_min_z;
    for (RwUInt32 i = 0; i < num_verts; ++i)
    {
        const float dx = verts[i].x - cx;
        const float dy = verts[i].y - cy;
        const float dz = verts[i].z - cz;
        const float zc = dx * ax + dy * ay + dz * az;
        if (zc <= 0.04f || zc >= best) continue;
        const float xc = fabsf(dx * rx + dy * ry + dz * rz);
        const float yc = fabsf(dx * ux + dy * uy + dz * uz);
        if (xc <= zc * tx + 0.05f && yc <= zc * ty + 0.05f)
        {
            best = zc;
        }
    }
    if (best < s_csn_cur_min_z) s_csn_cur_min_z = best;
}

__attribute__((noinline, cold, optimize("Os")))
static void csn_track_skinned_bones(const RwMatrix* hier_mats, const RwMatrix* model_ltm, RwUInt32 num_bones)
{
    if (!csn_should_track_z() || !hier_mats || num_bones == 0) return;
    const bool has_ltm = (model_ltm != NULL && !is_identity_rwmat(model_ltm));
    for (RwUInt32 b = 0; b < num_bones; ++b)
    {
        const RwV3d& bp = hier_mats[b].pos;
        float wx, wy, wz;
        if (has_ltm)
        {
            wx = bp.x * model_ltm->right.x + bp.y * model_ltm->up.x + bp.z * model_ltm->at.x + model_ltm->pos.x;
            wy = bp.x * model_ltm->right.y + bp.y * model_ltm->up.y + bp.z * model_ltm->at.y + model_ltm->pos.y;
            wz = bp.x * model_ltm->right.z + bp.y * model_ltm->up.z + bp.z * model_ltm->at.z + model_ltm->pos.z;
        }
        else
        {
            wx = bp.x;
            wy = bp.y;
            wz = bp.z;
        }
        float dx = wx - s_cam_pos.x;
        float dy = wy - s_cam_pos.y;
        float dz = wz - s_cam_pos.z;
        float zc = dx * s_cam_at.x + dy * s_cam_at.y + dz * s_cam_at.z;
        if (zc <= 0.04f) continue;
        float xc = fabsf(dx * s_cam_right.x + dy * s_cam_right.y + dz * s_cam_right.z);
        float yc = fabsf(dx * s_cam_up.x + dy * s_cam_up.y + dz * s_cam_up.z);
        if (xc <= zc * s_cam_tan_x + 0.35f && yc <= zc * s_cam_tan_y + 0.35f)
        {
            float zf = zc - 0.10f;
            if (zf < 0.05f) zf = 0.05f;
            csn_record_z(zf);
        }
    }
}

inline void csn_track_skin_ge_aabb(const PspFastPlane& p0, float cx, float cy, float cz,
                                   float ex, float ey, float ez, float& io_best_z)
{
    const float dc = p0.x * cx + p0.y * cy + p0.z * cz + p0.d;
    const float dr = p0.ax * ex + p0.ay * ey + p0.az * ez;
    float z_min = (dc - dr) + s_active_near_z;
    if (z_min < 0.05f) z_min = 0.05f;
    if (z_min < io_best_z) io_best_z = z_min;
}

void draw_world_triangles_clipped_planes(const BfPlane planes[6], const BfVertex* world_verts,
                                         size_t vert_count, bool clip_needed, unsigned plane_mask,
                                         bool use_world_model = false)
{
    if (!world_verts || vert_count < 3) return;
    ensure_tex_uv_f32();
    if (!clip_needed || (plane_mask & 0x3Fu) == 0u)
    {
        ensure_clip_space(vert_count);
        if (vert_count > CLIP_SCRATCH_VERTS) return;
        BfVertex* dst = s_clip_buf + s_clip_used;
        if (use_world_model)
        {
            memcpy(dst, world_verts, vert_count * sizeof(BfVertex));
            ensure_world_model();
        }
        else
        {
            psp_copy_verts_cam_rel(dst, world_verts, vert_count, s_cam_pos);
            ensure_cam_origin_model();
        }
        writeback_clip_range(dst, vert_count * sizeof(BfVertex));
        sceGuDrawArray(GU_TRIANGLES,
                       GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_3D,
                       (int)vert_count, NULL, dst);
        note_tex_draw();
        s_clip_used += vert_count;
        s_cur_stats.draws++;
        s_cur_stats.submitted_tris += (uint32_t)(vert_count / 3);
        return;
    }

    const bool time_clip = s_perf_sample || (s_render_profile && s_total_frames % 30u == 0);
    const uint64_t t_clip0 = time_clip ? platform_time_us() : 0ULL;
    // Clip in compact chunks (128 tris = 384 verts) so s_clip_buf (32768 verts)
    // almost never needs a synchronous mid-frame GE flush.
    // For camera-relative draws (!use_world_model), clip 32-tri sub-chunks through L1-hot
    // s_clip_cam_stage and write-only copy cam-relative vertices into s_clip_buf (zero reads).
    const size_t kChunkTris = 128;
    const size_t kChunkVerts = kChunkTris * 3;
    const size_t kSubVerts = 32 * 3;
    for (size_t off = 0; off < vert_count; off += kChunkVerts)
    {
        size_t chunk = vert_count - off;
        if (chunk > kChunkVerts) chunk = kChunkVerts;
        chunk -= (chunk % 3);
        if (chunk == 0) break;

        size_t reserve = chunk * 3u;
        if (reserve > CLIP_SCRATCH_VERTS) reserve = CLIP_SCRATCH_VERTS;
        ensure_clip_space(reserve);

        BfVertex* dst = s_clip_buf + s_clip_used;
        int out_verts = 0;
        uint32_t cstats_clipped = 0u;
        if (use_world_model)
        {
            out_verts = psp_clip_bf_triangles_masked_inline(planes, plane_mask, world_verts + off, chunk,
                                                            dst, CLIP_SCRATCH_VERTS - s_clip_used, cstats_clipped);
            if (out_verts < 0)
            {
                flush_gu_midframe();
                dst = s_clip_buf + s_clip_used;
                out_verts = psp_clip_bf_triangles_masked_inline(planes, plane_mask, world_verts + off, chunk,
                                                                dst, CLIP_SCRATCH_VERTS - s_clip_used, cstats_clipped);
            }
            if (out_verts <= 0) continue;
            ensure_world_model();
        }
        else
        {
            const size_t cap = CLIP_SCRATCH_VERTS - s_clip_used;
            size_t emitted = 0u;
            for (size_t sub = 0; sub < chunk; sub += kSubVerts)
            {
                size_t scnt = chunk - sub;
                if (scnt > kSubVerts) scnt = kSubVerts;
                uint32_t sub_clipped = 0u;
                int sv = psp_clip_bf_triangles_masked_inline(
                    planes, plane_mask, world_verts + off + sub, scnt,
                    s_clip_cam_stage, sizeof(s_clip_cam_stage) / sizeof(s_clip_cam_stage[0]), sub_clipped);
                if (sv <= 0) continue;
                if (emitted + (size_t)sv > cap)
                {
                    break;
                }
                psp_copy_verts_cam_rel(dst + emitted, s_clip_cam_stage, (size_t)sv, s_cam_pos);
                emitted += (size_t)sv;
                cstats_clipped += sub_clipped;
            }
            out_verts = (int)emitted;
            if (out_verts <= 0) continue;
            ensure_cam_origin_model();
        }

        s_cur_stats.clipped_tris += cstats_clipped;
        writeback_clip_range(dst, (size_t)out_verts * sizeof(BfVertex));
        sceGuDrawArray(GU_TRIANGLES,
                       GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_3D,
                       out_verts, NULL, dst);
        note_tex_draw();
        s_clip_used += (size_t)out_verts;
        s_cur_stats.draws++;
        s_cur_stats.submitted_tris += (uint32_t)(out_verts / 3);
    }
    if (time_clip) s_cur_stats.clip_us += (uint32_t)(platform_time_us() - t_clip0);
}

inline void draw_world_triangles_clipped_masked(const BfVertex* world_verts, size_t vert_count, bool clip_needed, unsigned plane_mask)
{
    draw_world_triangles_clipped_planes(s_guard_planes, world_verts, vert_count, clip_needed, plane_mask & 0x3Du);
}

inline void draw_world_triangles_clipped(const BfVertex* world_verts, size_t vert_count, bool clip_needed,
                                         bool use_world_model = false)
{
    draw_world_triangles_clipped_planes(s_guard_planes, world_verts, vert_count, clip_needed, 0x3Du, use_world_model);
}

__attribute__((optimize("Os")))
void build_psp_gu_chunks(PspGeometryWrap* gw)
{
    if (!gw || gw->chunk_cache_ready) return;
    gw->chunk_cache_ready = 1;

    PspGuGeomData* gu = gw->psp_gu_data;
    const bool is_v6 = psp_gu_is_v6(gu);
    if (!psp_gu_is_float_geom(gu) && !is_v6)
    {
        return;
    }
    const PspGuPosQuant16* pquants = is_v6 ? psp_gu_pos_quant_table(gu) : NULL;
    if (is_v6 && !pquants) return;

    const uint8_t* base = (const uint8_t*)gu;
    const PspGuMeshEntry* entries = (const PspGuMeshEntry*)(base + 16);
    const uint32_t mc = gu->mesh_count;

    uint32_t total_chunks = 0;
    uint32_t total_supers = 0;
    for (uint32_t mi = 0; mi < mc; ++mi)
    {
        const PspGuMeshEntry& e = entries[mi];
        if (e.vertex_count < 3 || (is_v6 && psp_gu_mesh_stride(gu, e) == 0u)) continue;
        // PSP1 table and indices were validated by the stream loader.
        uint32_t aligned_v = e.vertex_count - (e.vertex_count % 3u);
        uint32_t cc = (aligned_v + PSP_CHUNK_VERTS - 1u) / PSP_CHUNK_VERTS;
        total_chunks += cc;
        total_supers += (cc + PSP_SUPER_CHUNKS - 1u) / PSP_SUPER_CHUNKS;
    }
    if (total_chunks == 0) return;

    PspMeshChunkTable* tbl = (PspMeshChunkTable*)RwCalloc(1, sizeof(PspMeshChunkTable));
    if (!tbl) return;
    tbl->mesh_chunk_offset = (uint32_t*)RwCalloc(mc, sizeof(uint32_t));
    tbl->mesh_chunk_count = (uint32_t*)RwCalloc(mc, sizeof(uint32_t));
    tbl->mesh_super_offset = (uint32_t*)RwCalloc(mc, sizeof(uint32_t));
    tbl->mesh_super_count = (uint32_t*)RwCalloc(mc, sizeof(uint32_t));
    tbl->chunks = (PspMeshChunkBounds*)RwMalloc((size_t)total_chunks * sizeof(PspMeshChunkBounds));
    tbl->supers = (PspMeshChunkBounds*)RwMalloc((size_t)total_supers * sizeof(PspMeshChunkBounds));
    tbl->meshes = (PspMeshChunkBounds*)RwCalloc(mc, sizeof(PspMeshChunkBounds));
    if (!tbl->mesh_chunk_offset || !tbl->mesh_chunk_count || !tbl->mesh_super_offset ||
        !tbl->mesh_super_count || !tbl->chunks || !tbl->supers || !tbl->meshes)
    {
        if (tbl->mesh_chunk_offset) RwFree(tbl->mesh_chunk_offset);
        if (tbl->mesh_chunk_count) RwFree(tbl->mesh_chunk_count);
        if (tbl->mesh_super_offset) RwFree(tbl->mesh_super_offset);
        if (tbl->mesh_super_count) RwFree(tbl->mesh_super_count);
        if (tbl->chunks) RwFree(tbl->chunks);
        if (tbl->supers) RwFree(tbl->supers);
        if (tbl->meshes) RwFree(tbl->meshes);
        RwFree(tbl);
        return;
    }
    tbl->mesh_count = mc;
    tbl->total_chunks = total_chunks;
    tbl->total_supers = total_supers;

    uint32_t cursor = 0;
    uint32_t scursor = 0;
    for (uint32_t mi = 0; mi < mc; ++mi)
    {
        const PspGuMeshEntry& e = entries[mi];
        if (e.vertex_count < 3 || (is_v6 && psp_gu_mesh_stride(gu, e) == 0u)) continue;
        // PSP1 table and indices were validated by the stream loader.
        uint32_t aligned_v = e.vertex_count - (e.vertex_count % 3u);
        const PspStaticVertices src(base, e, mi);

        tbl->mesh_chunk_offset[mi] = cursor;
        tbl->mesh_super_offset[mi] = scursor;
        uint32_t ccount = 0;
        if (src.is_v24())
        {
            const float ax = gw->has_world_anchor ? gw->world_anchor[0] : 0.0f;
            const float ay = gw->has_world_anchor ? gw->world_anchor[1] : 0.0f;
            const float az = gw->has_world_anchor ? gw->world_anchor[2] : 0.0f;
            for (uint32_t off = 0; off < aligned_v; off += PSP_CHUNK_VERTS)
            {
                uint32_t cnt = aligned_v - off;
                if (cnt > PSP_CHUNK_VERTS) cnt = PSP_CHUNK_VERTS;
                const PspGuVertex24& v0 = src.v24(off);
                float minx = v0.x, maxx = v0.x;
                float miny = v0.y, maxy = v0.y;
                float minz = v0.z, maxz = v0.z;
                for (uint32_t vi = 1; vi < cnt; ++vi)
                {
                    const PspGuVertex24& v = src.v24(off + vi);
                    if (v.x < minx) minx = v.x; else if (v.x > maxx) maxx = v.x;
                    if (v.y < miny) miny = v.y; else if (v.y > maxy) maxy = v.y;
                    if (v.z < minz) minz = v.z; else if (v.z > maxz) maxz = v.z;
                }
                PspMeshChunkBounds& cb = tbl->chunks[cursor++];
                cb.cx = (minx + maxx) * 0.5f + ax;
                cb.cy = (miny + maxy) * 0.5f + ay;
                cb.cz = (minz + maxz) * 0.5f + az;
                cb.ex = (maxx - minx) * 0.5f;
                cb.ey = (maxy - miny) * 0.5f;
                cb.ez = (maxz - minz) * 0.5f;
                ccount++;
            }
        }
        else if (is_v6)
        {
            // Dequantize int16 positions into model-local space (applying q, before ltm)
            // so AABBs match prepare_local_planes_for_static() (ltm without q).
            const uint32_t fmt = psp_gu_mesh_fmt(e);
            const uint32_t stride = psp_gu_mesh_stride(gu, e);
            const uint32_t pos_off = (fmt == PSP_GU_MESH_FMT_V16_C5650) ? 6u : 8u;
            const uint32_t unique = psp_gu_unique_vertices(e);
            const uint8_t* vbase = base + e.vertex_offset;
            const uint16_t* idx = unique ? (const uint16_t*)(base + psp_gu_index_offset_stride(e, stride)) : NULL;
            const PspGuPosQuant16& q = pquants[mi];
            const float pos_step = q.pos_scale * (1.0f / 32768.0f);
            const float pad = pos_step * 0.5f + 0.002f;
            for (uint32_t off = 0; off < aligned_v; off += PSP_CHUNK_VERTS)
            {
                uint32_t cnt = aligned_v - off;
                if (cnt > PSP_CHUNK_VERTS) cnt = PSP_CHUNK_VERTS;
                const uint32_t si0 = idx ? (uint32_t)idx[off] : off;
                const int16_t* p0 = (const int16_t*)(vbase + (size_t)si0 * stride + pos_off);
                int iminx = p0[0], imaxx = p0[0];
                int iminy = p0[1], imaxy = p0[1];
                int iminz = p0[2], imaxz = p0[2];
                for (uint32_t vi = 1u; vi < cnt; ++vi)
                {
                    const uint32_t si = idx ? (uint32_t)idx[off + vi] : (off + vi);
                    const int16_t* pv = (const int16_t*)(vbase + (size_t)si * stride + pos_off);
                    const int vx = pv[0], vy = pv[1], vz = pv[2];
                    if (vx < iminx) iminx = vx; else if (vx > imaxx) imaxx = vx;
                    if (vy < iminy) iminy = vy; else if (vy > imaxy) imaxy = vy;
                    if (vz < iminz) iminz = vz; else if (vz > imaxz) imaxz = vz;
                }
                const float minx = (float)iminx * pos_step + q.ox;
                const float maxx = (float)imaxx * pos_step + q.ox;
                const float miny = (float)iminy * pos_step + q.oy;
                const float maxy = (float)imaxy * pos_step + q.oy;
                const float minz = (float)iminz * pos_step + q.oz;
                const float maxz = (float)imaxz * pos_step + q.oz;
                PspMeshChunkBounds& cb = tbl->chunks[cursor++];
                cb.cx = (minx + maxx) * 0.5f;
                cb.cy = (miny + maxy) * 0.5f;
                cb.cz = (minz + maxz) * 0.5f;
                cb.ex = (maxx - minx) * 0.5f + pad;
                cb.ey = (maxy - miny) * 0.5f + pad;
                cb.ez = (maxz - minz) * 0.5f + pad;
                ccount++;
            }
        }
        else
        {
            for (uint32_t off = 0; off < aligned_v; off += PSP_CHUNK_VERTS)
            {
                uint32_t cnt = aligned_v - off;
                if (cnt > PSP_CHUNK_VERTS) cnt = PSP_CHUNK_VERTS;
                float minx = src[off].x, maxx = minx;
                float miny = src[off].y, maxy = miny;
                float minz = src[off].z, maxz = minz;
                for (uint32_t vi = 1; vi < cnt; ++vi)
                {
                    const PspGuVertex28& v = src[off + vi];
                    if (v.x < minx) minx = v.x; else if (v.x > maxx) maxx = v.x;
                    if (v.y < miny) miny = v.y; else if (v.y > maxy) maxy = v.y;
                    if (v.z < minz) minz = v.z; else if (v.z > maxz) maxz = v.z;
                }
                PspMeshChunkBounds& cb = tbl->chunks[cursor++];
                cb.cx = (minx + maxx) * 0.5f;
                cb.cy = (miny + maxy) * 0.5f;
                cb.cz = (minz + maxz) * 0.5f;
                cb.ex = (maxx - minx) * 0.5f;
                cb.ey = (maxy - miny) * 0.5f;
                cb.ez = (maxz - minz) * 0.5f;
                ccount++;
            }
        }
        tbl->mesh_chunk_count[mi] = ccount;

        uint32_t cbase = tbl->mesh_chunk_offset[mi];
        uint32_t scount = 0;
        for (uint32_t ci = 0; ci < ccount; ci += PSP_SUPER_CHUNKS)
        {
            uint32_t cend = ci + PSP_SUPER_CHUNKS;
            if (cend > ccount) cend = ccount;
            const PspMeshChunkBounds& c0 = tbl->chunks[cbase + ci];
            if (cend == ci + 1u)
            {
                tbl->supers[scursor++] = c0;
            }
            else
            {
                float minx = c0.cx - c0.ex, maxx = c0.cx + c0.ex;
                float miny = c0.cy - c0.ey, maxy = c0.cy + c0.ey;
                float minz = c0.cz - c0.ez, maxz = c0.cz + c0.ez;
                for (uint32_t k = ci + 1u; k < cend; ++k)
                {
                    const PspMeshChunkBounds& ck = tbl->chunks[cbase + k];
                    if (ck.cx - ck.ex < minx) minx = ck.cx - ck.ex;
                    if (ck.cx + ck.ex > maxx) maxx = ck.cx + ck.ex;
                    if (ck.cy - ck.ey < miny) miny = ck.cy - ck.ey;
                    if (ck.cy + ck.ey > maxy) maxy = ck.cy + ck.ey;
                    if (ck.cz - ck.ez < minz) minz = ck.cz - ck.ez;
                    if (ck.cz + ck.ez > maxz) maxz = ck.cz + ck.ez;
                }
                PspMeshChunkBounds& sb = tbl->supers[scursor++];
                sb.cx = (minx + maxx) * 0.5f;
                sb.cy = (miny + maxy) * 0.5f;
                sb.cz = (minz + maxz) * 0.5f;
                sb.ex = (maxx - minx) * 0.5f;
                sb.ey = (maxy - miny) * 0.5f;
                sb.ez = (maxz - minz) * 0.5f;
            }
            scount++;
        }
        tbl->mesh_super_count[mi] = scount;
        // Union the existing child bounds, with outward padding so a parent
        // cannot exclude a child because of center/extent float rounding.
        const PspMeshChunkBounds& first = tbl->chunks[cbase];
        float lo[3] = {first.cx - first.ex, first.cy - first.ey, first.cz - first.ez};
        float hi[3] = {first.cx + first.ex, first.cy + first.ey, first.cz + first.ez};
        for (uint32_t ci = 0; ci < scount; ++ci)
        {
            const PspMeshChunkBounds& b = tbl->supers[tbl->mesh_super_offset[mi] + ci];
            const float c[3] = {b.cx, b.cy, b.cz};
            const float e[3] = {b.ex, b.ey, b.ez};
            for (unsigned axis = 0; axis < 3; ++axis)
            {
                if (c[axis] - e[axis] < lo[axis]) lo[axis] = c[axis] - e[axis];
                if (c[axis] + e[axis] > hi[axis]) hi[axis] = c[axis] + e[axis];
            }
        }
        PspMeshChunkBounds& mb = tbl->meshes[mi];
        float center[3], extent[3];
        for (unsigned axis = 0; axis < 3; ++axis)
        {
            center[axis] = lo[axis] * 0.5f + hi[axis] * 0.5f;
            extent[axis] = fmaxf(center[axis] - lo[axis], hi[axis] - center[axis]);
            extent[axis] += 4.0f * FLT_EPSILON * (fabsf(center[axis]) + extent[axis] + 1.0f);
        }
        mb.cx = center[0]; mb.cy = center[1]; mb.cz = center[2];
        mb.ex = extent[0]; mb.ey = extent[1]; mb.ez = extent[2];
    }
    gw->psp_gu_chunks = tbl;
}

inline void transform_planes_to_local(const PspFastPlane world_in[6], const RwMatrix* m,
                                      PspFastPlane local_out[6])
{
    for (int i = 0; i < 6; ++i)
    {
        const PspFastPlane& wp = world_in[i];
        PspFastPlane& lp = local_out[i];
        lp.x = wp.x * m->right.x + wp.y * m->right.y + wp.z * m->right.z;
        lp.y = wp.x * m->up.x    + wp.y * m->up.y    + wp.z * m->up.z;
        lp.z = wp.x * m->at.x    + wp.y * m->at.y    + wp.z * m->at.z;
        lp.d = wp.x * m->pos.x   + wp.y * m->pos.y   + wp.z * m->pos.z + wp.d;
        lp.ax = fabsf(lp.x);
        lp.ay = fabsf(lp.y);
        lp.az = fabsf(lp.z);
    }
}

// Fast unrolled chunk classifier using precomputed plane abs normals:
// returns -1 (culled outside frustum), 1 (safely inside guardband, fast HW path),
// or 0 (straddles guardband, out_guard_mask has exact violated planes; far plane bit 1 omitted
// because PSP GE GU_CLIP_PLANES clips far Z in hardware; near plane bit 0 reused directly).
inline int classify_chunk_fast(const PspFastPlane* clip_pl, const PspFastPlane* guard_pl,
                               float cx, float cy, float cz, float ex, float ey, float ez,
                               unsigned& out_clip_mask, unsigned& out_guard_mask)
{
    unsigned cmask = 0u;
    // Order: near(0), left(2), right(3), top(4), bottom(5), far(1) for earliest reject.
    {
        const PspFastPlane& p = clip_pl[0];
        float c = p.x * cx + p.y * cy + p.z * cz + p.d;
        float r = p.ax * ex + p.ay * ey + p.az * ez;
        if (c + r < 0.0f) return -1;
        if (c - r < 0.0f) cmask |= 1u;
    }
    {
        const PspFastPlane& p = clip_pl[2];
        float c = p.x * cx + p.y * cy + p.z * cz + p.d;
        float r = p.ax * ex + p.ay * ey + p.az * ez;
        if (c + r < 0.0f) return -1;
        if (c - r < 0.0f) cmask |= 4u;
    }
    {
        const PspFastPlane& p = clip_pl[3];
        float c = p.x * cx + p.y * cy + p.z * cz + p.d;
        float r = p.ax * ex + p.ay * ey + p.az * ez;
        if (c + r < 0.0f) return -1;
        if (c - r < 0.0f) cmask |= 8u;
    }
    {
        const PspFastPlane& p = clip_pl[4];
        float c = p.x * cx + p.y * cy + p.z * cz + p.d;
        float r = p.ax * ex + p.ay * ey + p.az * ez;
        if (c + r < 0.0f) return -1;
        if (c - r < 0.0f) cmask |= 16u;
    }
    {
        const PspFastPlane& p = clip_pl[5];
        float c = p.x * cx + p.y * cy + p.z * cz + p.d;
        float r = p.ax * ex + p.ay * ey + p.az * ez;
        if (c + r < 0.0f) return -1;
        if (c - r < 0.0f) cmask |= 32u;
    }
    {
        const PspFastPlane& p = clip_pl[1];
        float c = p.x * cx + p.y * cy + p.z * cz + p.d;
        float r = p.ax * ex + p.ay * ey + p.az * ez;
        if (c + r < 0.0f) return -1;
        if (c - r < 0.0f) cmask |= 2u;
    }

    out_clip_mask = cmask;
    if (cmask == 0u)
    {
        out_guard_mask = 0u;
        return 1;
    }
    // Near plane (bit 0) is identical in clip and guard planes; only check violated side planes 2..5.
    unsigned gmask = cmask & 1u;
    unsigned side = cmask & 0x3Cu;
    if (side)
    {
        if (side & 4u)
        {
            const PspFastPlane& gp = guard_pl[2];
            if ((gp.x * cx + gp.y * cy + gp.z * cz + gp.d) - (gp.ax * ex + gp.ay * ey + gp.az * ez) < 0.0f) gmask |= 4u;
        }
        if (side & 8u)
        {
            const PspFastPlane& gp = guard_pl[3];
            if ((gp.x * cx + gp.y * cy + gp.z * cz + gp.d) - (gp.ax * ex + gp.ay * ey + gp.az * ez) < 0.0f) gmask |= 8u;
        }
        if (side & 16u)
        {
            const PspFastPlane& gp = guard_pl[4];
            if ((gp.x * cx + gp.y * cy + gp.z * cz + gp.d) - (gp.ax * ex + gp.ay * ey + gp.az * ez) < 0.0f) gmask |= 16u;
        }
        if (side & 32u)
        {
            const PspFastPlane& gp = guard_pl[5];
            if ((gp.x * cx + gp.y * cy + gp.z * cz + gp.d) - (gp.ax * ex + gp.ay * ey + gp.az * ez) < 0.0f) gmask |= 32u;
        }
    }
    out_guard_mask = gmask;
    return gmask == 0u ? 1 : 0;
}

// Hierarchical child-chunk scalar reference classifier: only tests frustum planes that
// the enclosing superchunk actually straddled (parent_clip_mask) and guardband planes
// that the superchunk straddled (parent_guard_mask).
inline int classify_chunk_masked(const PspFastPlane* clip_pl, const PspFastPlane* guard_pl,
                                 float cx, float cy, float cz, float ex, float ey, float ez,
                                 unsigned parent_clip_mask, unsigned parent_guard_mask,
                                 unsigned& out_clip_mask, unsigned& out_guard_mask)
{
    unsigned cmask = 0u;
    if (parent_clip_mask & 1u)
    {
        const PspFastPlane& p = clip_pl[0];
        float c = p.x * cx + p.y * cy + p.z * cz + p.d;
        float r = p.ax * ex + p.ay * ey + p.az * ez;
        if (c + r < 0.0f) return -1;
        if (c - r < 0.0f) cmask |= 1u;
    }
    if (parent_clip_mask & 4u)
    {
        const PspFastPlane& p = clip_pl[2];
        float c = p.x * cx + p.y * cy + p.z * cz + p.d;
        float r = p.ax * ex + p.ay * ey + p.az * ez;
        if (c + r < 0.0f) return -1;
        if (c - r < 0.0f) cmask |= 4u;
    }
    if (parent_clip_mask & 8u)
    {
        const PspFastPlane& p = clip_pl[3];
        float c = p.x * cx + p.y * cy + p.z * cz + p.d;
        float r = p.ax * ex + p.ay * ey + p.az * ez;
        if (c + r < 0.0f) return -1;
        if (c - r < 0.0f) cmask |= 8u;
    }
    if (parent_clip_mask & 16u)
    {
        const PspFastPlane& p = clip_pl[4];
        float c = p.x * cx + p.y * cy + p.z * cz + p.d;
        float r = p.ax * ex + p.ay * ey + p.az * ez;
        if (c + r < 0.0f) return -1;
        if (c - r < 0.0f) cmask |= 16u;
    }
    if (parent_clip_mask & 32u)
    {
        const PspFastPlane& p = clip_pl[5];
        float c = p.x * cx + p.y * cy + p.z * cz + p.d;
        float r = p.ax * ex + p.ay * ey + p.az * ez;
        if (c + r < 0.0f) return -1;
        if (c - r < 0.0f) cmask |= 32u;
    }
    if (parent_clip_mask & 2u)
    {
        const PspFastPlane& p = clip_pl[1];
        float c = p.x * cx + p.y * cy + p.z * cz + p.d;
        float r = p.ax * ex + p.ay * ey + p.az * ez;
        if (c + r < 0.0f) return -1;
        if (c - r < 0.0f) cmask |= 2u;
    }

    out_clip_mask = cmask;
    unsigned gmask = cmask & (parent_guard_mask & 1u);
    unsigned side = cmask & parent_guard_mask & 0x3Cu;
    if (side)
    {
        if (side & 4u)
        {
            const PspFastPlane& gp = guard_pl[2];
            if ((gp.x * cx + gp.y * cy + gp.z * cz + gp.d) - (gp.ax * ex + gp.ay * ey + gp.az * ez) < 0.0f) gmask |= 4u;
        }
        if (side & 8u)
        {
            const PspFastPlane& gp = guard_pl[3];
            if ((gp.x * cx + gp.y * cy + gp.z * cz + gp.d) - (gp.ax * ex + gp.ay * ey + gp.az * ez) < 0.0f) gmask |= 8u;
        }
        if (side & 16u)
        {
            const PspFastPlane& gp = guard_pl[4];
            if ((gp.x * cx + gp.y * cy + gp.z * cz + gp.d) - (gp.ax * ex + gp.ay * ey + gp.az * ez) < 0.0f) gmask |= 16u;
        }
        if (side & 32u)
        {
            const PspFastPlane& gp = guard_pl[5];
            if ((gp.x * cx + gp.y * cy + gp.z * cz + gp.d) - (gp.ax * ex + gp.ay * ey + gp.az * ez) < 0.0f) gmask |= 32u;
        }
    }
    out_guard_mask = gmask;
    return gmask == 0u ? 1 : 0;
}

// Fast cull-only AABB test for superchunks whose parent mesh is already safely inside the
// GE guardband (mesh_guard_mask == 0): only tests c + r < 0 against active clip planes.
inline bool is_chunk_outside_masked(const PspFastPlane* clip_pl,
                                    float cx, float cy, float cz, float ex, float ey, float ez,
                                    unsigned clip_mask)
{
    if (clip_mask & 1u)
    {
        const PspFastPlane& p = clip_pl[0];
        if ((p.x * cx + p.y * cy + p.z * cz + p.d) + (p.ax * ex + p.ay * ey + p.az * ez) < 0.0f) return true;
    }
    if (clip_mask & 4u)
    {
        const PspFastPlane& p = clip_pl[2];
        if ((p.x * cx + p.y * cy + p.z * cz + p.d) + (p.ax * ex + p.ay * ey + p.az * ez) < 0.0f) return true;
    }
    if (clip_mask & 8u)
    {
        const PspFastPlane& p = clip_pl[3];
        if ((p.x * cx + p.y * cy + p.z * cz + p.d) + (p.ax * ex + p.ay * ey + p.az * ez) < 0.0f) return true;
    }
    if (clip_mask & 16u)
    {
        const PspFastPlane& p = clip_pl[4];
        if ((p.x * cx + p.y * cy + p.z * cz + p.d) + (p.ax * ex + p.ay * ey + p.az * ez) < 0.0f) return true;
    }
    if (clip_mask & 32u)
    {
        const PspFastPlane& p = clip_pl[5];
        if ((p.x * cx + p.y * cy + p.z * cz + p.d) + (p.ax * ex + p.ay * ey + p.az * ez) < 0.0f) return true;
    }
    if (clip_mask & 2u)
    {
        const PspFastPlane& p = clip_pl[1];
        if ((p.x * cx + p.y * cy + p.z * cz + p.d) + (p.ax * ex + p.ay * ey + p.az * ez) < 0.0f) return true;
    }
    return false;
}

inline uint8_t guard_side_outcode_planes(const PspFastPlane* gp, unsigned side_mask,
                                         float vx, float vy, float vz)
{
    uint8_t oc = 0u;
    if ((side_mask & 4u)  && (gp[2].x * vx + gp[2].y * vy + gp[2].z * vz + gp[2].d) < 0.0f) oc |= 4u;
    if ((side_mask & 8u)  && (gp[3].x * vx + gp[3].y * vy + gp[3].z * vz + gp[3].d) < 0.0f) oc |= 8u;
    if ((side_mask & 16u) && (gp[4].x * vx + gp[4].y * vy + gp[4].z * vz + gp[4].d) < 0.0f) oc |= 16u;
    if ((side_mask & 32u) && (gp[5].x * vx + gp[5].y * vy + gp[5].z * vz + gp[5].d) < 0.0f) oc |= 32u;
    return oc;
}

inline uint8_t guard_side_outcode(unsigned side_mask, float vx, float vy, float vz)
{
    return guard_side_outcode_planes(s_fast_guard_planes, side_mask, vx, vy, vz);
}

struct PspChunkTestCtx
{
    const PspSimdPlane4* clip_s4;
    const PspFastPlane* clip_pl;
    const PspFastPlane* guard_pl;
};

// Forward declaration of unified 1..8 chunk classifier.
#if defined(__GNUC__)
__attribute__((noinline, noclone))
#endif
static void classify_child_chunks_batch(const PspChunkTestCtx* ctx,
                                        const PspMeshChunkBounds* chunks,
                                        uint32_t count,
                                        unsigned parent_masks,
                                        int16_t* out_res);

// Packed 3-register-arg classifiers for draw_static_psp1_atomic (single I-cache copy).
// Return value: < 0 culled; >= 0 clip_mask | (guard_mask << 8).
static inline int classify_chunk_fast_simd4_packed(const PspChunkTestCtx* ctx,
                                                   const PspMeshChunkBounds* b)
{
    int16_t r;
    classify_child_chunks_batch(ctx, b, 1u, 0x3D3Fu, &r);
    return (int)r;
}

// Unified 1..8 chunk classifier (noinline, noclone -> single copy in 16 KiB I-cache).
// Eliminates per-chunk call overhead for superchunk children AND replaces separate
// fast/masked single-chunk classifiers so the entire renv hot loop stays < 14 KiB.
#if defined(__GNUC__)
__attribute__((noinline, noclone))
#endif
static void classify_child_chunks_batch(const PspChunkTestCtx* ctx,
                                        const PspMeshChunkBounds* chunks,
                                        uint32_t count,
                                        unsigned parent_masks,
                                        int16_t* out_res)
{
    const PspSimdPlane4& clip_s4 = *ctx->clip_s4;
    const PspFastPlane* const clip_pl = ctx->clip_pl;
    const PspFastPlane* const guard_pl = ctx->guard_pl;
    const unsigned parent_clip_mask = parent_masks & 0x3Fu;
    const unsigned parent_guard_mask = (parent_masks >> 8) & 0x3Fu;
    const unsigned m4 = parent_clip_mask & 0x1Du;
    const bool use_vfpu4 = ((m4 & (m4 - 1u)) != 0u);
    const int single_pi = (m4 == 1u) ? 0 : (m4 == 4u) ? 2 : (m4 == 8u) ? 3 : 4;
    const bool test_bot = (parent_clip_mask & 32u) != 0u;
    const bool test_far = (parent_clip_mask & 2u) != 0u;
#if BFBB_HAS_PSP_VFPU
    const bool vfpu_batch = use_vfpu4 && count > 0u && g_psp_vfpu_enabled && psp_is_aligned16(&clip_s4);
    if (__builtin_expect(vfpu_batch, 1))
    {
        psp_vfpu_load_aabb4_planes(&clip_s4);
    }
#endif

    for (uint32_t k = 0; k < count; ++k)
    {
        const PspMeshChunkBounds& b = chunks[k];
        const float cx = b.cx, cy = b.cy, cz = b.cz;
        const float ex = b.ex, ey = b.ey, ez = b.ez;
        unsigned cmask = 0u;
        if (use_vfpu4)
        {
#if BFBB_HAS_PSP_VFPU
            int vres = __builtin_expect(vfpu_batch, 1)
                ? psp_vfpu_cull_aabb4_loaded(cx, cy, cz, ex, ey, ez, cmask)
                : psp_scalar_cull_aabb4_cold(clip_s4, cx, cy, cz, ex, ey, ez, cmask);
#else
            int vres = psp_vfpu_cull_aabb4(clip_s4, cx, cy, cz, ex, ey, ez, cmask);
#endif
            if (vres < 0)
            {
                out_res[k] = -1;
                continue;
            }
            cmask &= m4;
        }
        else if (m4 != 0u)
        {
            const PspFastPlane& p = clip_pl[single_pi];
            const float c = p.x * cx + p.y * cy + p.z * cz + p.d;
            const float r = p.ax * ex + p.ay * ey + p.az * ez;
            if (c + r < 0.0f) { out_res[k] = -1; continue; }
            if (c - r < 0.0f) cmask |= m4;
        }
        if (test_bot)
        {
            const PspFastPlane& p = clip_pl[5];
            const float c = p.x * cx + p.y * cy + p.z * cz + p.d;
            const float r = p.ax * ex + p.ay * ey + p.az * ez;
            if (c + r < 0.0f) { out_res[k] = -1; continue; }
            if (c - r < 0.0f) cmask |= 32u;
        }
        if (test_far)
        {
            const PspFastPlane& p = clip_pl[1];
            const float c = p.x * cx + p.y * cy + p.z * cz + p.d;
            const float r = p.ax * ex + p.ay * ey + p.az * ez;
            if (c + r < 0.0f) { out_res[k] = -1; continue; }
            if (c - r < 0.0f) cmask |= 2u;
        }
        unsigned gmask = cmask & (parent_guard_mask & 1u);
        unsigned side = cmask & parent_guard_mask & 0x3Cu;
        if (side)
        {
            if (side & 4u)
            {
                const PspFastPlane& gp = guard_pl[2];
                if ((gp.x * cx + gp.y * cy + gp.z * cz + gp.d) - (gp.ax * ex + gp.ay * ey + gp.az * ez) < 0.0f) gmask |= 4u;
            }
            if (side & 8u)
            {
                const PspFastPlane& gp = guard_pl[3];
                if ((gp.x * cx + gp.y * cy + gp.z * cz + gp.d) - (gp.ax * ex + gp.ay * ey + gp.az * ez) < 0.0f) gmask |= 8u;
            }
            if (side & 16u)
            {
                const PspFastPlane& gp = guard_pl[4];
                if ((gp.x * cx + gp.y * cy + gp.z * cz + gp.d) - (gp.ax * ex + gp.ay * ey + gp.az * ez) < 0.0f) gmask |= 16u;
            }
            if (side & 32u)
            {
                const PspFastPlane& gp = guard_pl[5];
                if ((gp.x * cx + gp.y * cy + gp.z * cz + gp.d) - (gp.ax * ex + gp.ay * ey + gp.az * ez) < 0.0f) gmask |= 32u;
            }
        }
        out_res[k] = (int16_t)(cmask | (gmask << 8));
    }
}

static inline int classify_chunk_masked_packed(const PspChunkTestCtx* ctx,
                                               const PspMeshChunkBounds* b,
                                               unsigned parent_masks)
{
    int16_t r;
    classify_child_chunks_batch(ctx, b, 1u, parent_masks, &r);
    return (int)r;
}

#if defined(__GNUC__)
__attribute__((noinline, noclone, unused))
#endif
static bool is_chunk_outside_masked_simd4_packed(const PspChunkTestCtx* ctx,
                                                 const PspMeshChunkBounds* b,
                                                 unsigned clip_mask)
{
    const float cx = b->cx, cy = b->cy, cz = b->cz;
    const float ex = b->ex, ey = b->ey, ez = b->ez;
    const PspFastPlane* const clip_pl = ctx->clip_pl;
    const unsigned m4 = clip_mask & 0x1Du;
    if ((m4 & (m4 - 1u)) != 0u)
    {
        unsigned dummy = 0u;
        if (psp_vfpu_cull_aabb4(*ctx->clip_s4, cx, cy, cz, ex, ey, ez, dummy) < 0)
            return true;
        if (clip_mask & 32u)
        {
            const PspFastPlane& p = clip_pl[5];
            if ((p.x * cx + p.y * cy + p.z * cz + p.d) + (p.ax * ex + p.ay * ey + p.az * ez) < 0.0f) return true;
        }
        if (clip_mask & 2u)
        {
            const PspFastPlane& p = clip_pl[1];
            if ((p.x * cx + p.y * cy + p.z * cz + p.d) + (p.ax * ex + p.ay * ey + p.az * ez) < 0.0f) return true;
        }
        return false;
    }
    return is_chunk_outside_masked(clip_pl, cx, cy, cz, ex, ey, ez, clip_mask);
}

// Recorder for dual-pass UV-animated water/goo overlays (xFXanimUV2PTexture):
// Pass 1 records each emitted static HW run and clipped s_clip_buf batch; Pass 2 replays them
// directly without re-transforming local planes, re-culling chunks, or re-clipping triangles.
struct PspDualPassOp
{
    uint32_t first;
    uint32_t count;
    uint16_t mesh_idx;
    uint8_t is_clip;
    uint8_t pad;
};
enum { PSP_DUAL_PASS_MAX_OPS = 128 };
struct PspDualPassRecorder
{
    PspDualPassOp ops[PSP_DUAL_PASS_MAX_OPS];
    uint32_t op_count;
    uint32_t start_flushes;
    uint16_t cur_mesh;
    bool overflow;

    void reset(uint32_t cur_flushes)
    {
        op_count = 0;
        start_flushes = cur_flushes;
        cur_mesh = 0;
        overflow = false;
    }
    void record(uint32_t first, uint32_t count, uint8_t is_clip)
    {
        if (overflow || count < 3u) return;
        if (op_count >= PSP_DUAL_PASS_MAX_OPS)
        {
            overflow = true;
            return;
        }
        PspDualPassOp& o = ops[op_count++];
        o.first = first;
        o.count = count;
        o.mesh_idx = cur_mesh;
        o.is_clip = is_clip;
        o.pad = 0;
    }
};
static PspDualPassRecorder* s_dual_pass_rec = NULL;

__attribute__((noinline))
static void flush_static_clip_batch(size_t& clip_batch_start, size_t& clip_batch_verts,
                                    bool identity, bool& model_loaded,
                                    const float* world_anchor = NULL)
{
    if (clip_batch_verts < 3)
    {
        clip_batch_verts = 0;
        return;
    }
    BfVertex* dst = s_clip_buf + clip_batch_start;
    // Static world JSP meshes (identity == true) submit unclipped runs via
    // ensure_static_world_model() (world-space or 64m sector-anchored vertices).
    // Keep clipped world chunks on the exact same world-model GE path so shared
    // boundary vertices quantize identically in 24-bit GE float (no 1px ground seams).
    if (identity)
    {
        ensure_static_world_model(world_anchor);
    }
    else
    {
        // Transformed static clip chunks write camera-relative vertices directly (write-only s_clip_buf).
        ensure_cam_origin_model();
    }
    writeback_clip_range(dst, clip_batch_verts * sizeof(BfVertex));
    model_loaded = false;
    ensure_tex_uv_f32();
    sceGuDrawArray(GU_TRIANGLES,
                   GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_3D,
                   (int)clip_batch_verts, NULL, dst);
    note_tex_draw();
    s_cur_stats.draws++;
    s_cur_stats.submitted_tris += (uint32_t)(clip_batch_verts / 3u);
    if (__builtin_expect(s_dual_pass_rec != NULL, 0))
    {
        s_dual_pass_rec->record((uint32_t)clip_batch_start, (uint32_t)clip_batch_verts, 1u);
    }
    clip_batch_verts = 0;
}

__attribute__((noinline, cold))
static void reserve_static_clip_batch_overflow(size_t& clip_batch_start, size_t& clip_batch_verts,
                                               bool identity, bool& model_loaded,
                                               const float* world_anchor = NULL)
{
    if (clip_batch_verts > 0)
    {
        flush_static_clip_batch(clip_batch_start, clip_batch_verts, identity, model_loaded, world_anchor);
    }
    flush_gu_midframe();
    model_loaded = false;
    clip_batch_start = s_clip_used;
}

static inline void reserve_static_clip_batch(size_t reserve, size_t& clip_batch_start,
                                             size_t& clip_batch_verts,
                                             bool identity, bool& model_loaded,
                                             const float* world_anchor = NULL)
{
    if (clip_batch_verts == 0)
    {
        s_clip_used = (s_clip_used + 1u) & ~(size_t)1u;
        if (__builtin_expect(s_clip_used + reserve > CLIP_SCRATCH_VERTS, 0))
        {
            reserve_static_clip_batch_overflow(clip_batch_start, clip_batch_verts, identity, model_loaded, world_anchor);
        }
        else
        {
            clip_batch_start = s_clip_used;
        }
    }
    else if (__builtin_expect(s_clip_used + reserve > CLIP_SCRATCH_VERTS, 0))
    {
        reserve_static_clip_batch_overflow(clip_batch_start, clip_batch_verts, identity, model_loaded, world_anchor);
    }
}

__attribute__((noinline))
static void draw_static_elements(PspStaticVertices src, uint32_t count)
{
    const bool sample = s_render_profile && s_total_frames % 30u == 0;
    const uint64_t start = sample ? platform_time_us() : 0;
    ++s_cur_stats.static_submit_calls;
    if (__builtin_expect(s_dual_pass_rec != NULL, 0))
    {
        s_dual_pass_rec->record(src.first, count, 0u);
    }
    ensure_tex_uv_f32();
    const int base_vtype = src.is_v24()
        ? (GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_3D)
        : (GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_NORMAL_8BIT | GU_VERTEX_32BITF | GU_TRANSFORM_3D);
    // GE PRIM count is 16-bit. Split only on triangle boundaries.
    while (count)
    {
        const uint32_t n = count > 65535u ? 65520u : count;
        const uint16_t* indices = src.indices;
        unsigned elements = n;
        const bool strip = psp_ordered_strip_range(src.strip, src.first, n, indices, elements);
        if (strip) { s_strip_list_refs += n; s_strip_refs += elements; ++s_strip_draws; }
        if (s_static_world_scope) { s_world_list_refs += n; s_world_actual_refs += elements; }
        sceGuDrawArray(strip ? GU_TRIANGLE_STRIP : GU_TRIANGLES,
                       base_vtype | ((src.indices || strip) ? GU_INDEX_16BIT : 0),
                       (int)elements, indices, src.raw_vertices());
        note_tex_draw();
        s_cur_stats.draws++;
        s_cur_stats.submitted_tris += n / 3u;
        s_cur_stats.static_fast_tris += n / 3u;
        src = src + n;
        count -= n;
    }
    if (sample) s_cur_stats.static_submit_us += (uint32_t)(platform_time_us() - start);
}

__attribute__((noinline))
static void flush_static_hw_run(const PspStaticVertices& src, uint32_t& hw_start, uint32_t& hw_end,
                                bool identity, bool& model_loaded, const ScePspFMatrix4& psp_model,
                                const float* world_anchor = NULL)
{
    if (hw_end <= hw_start) return;
    if (identity)
    {
        ensure_static_world_model(world_anchor);
    }
    else if (!model_loaded)
    {
        safe_gu_set_model_matrix(&psp_model);
        s_model_state = PSP_MODEL_CUSTOM;
        model_loaded = true;
    }
    uint32_t rcnt = hw_end - hw_start;
    const PspStaticVertices run = src + hw_start;
    draw_static_elements(run, rcnt);
    hw_start = 0;
    hw_end = 0;
}

__attribute__((noinline))
static void prepare_local_planes_for_static(const RwMatrix* m,
                                            PspFastPlane local_clip[6],
                                            PspFastPlane local_guard[6],
                                            PspSimdPlane4& local_clip_s4)
{
    transform_planes_to_local(s_fast_clip_planes, m, local_clip);
    // Near guard plane is identical to near clip plane; far guard plane (index 1) is unused
    // because PSP GE clips far Z in hardware. Transform only the 4 side guard planes (10 vs 12).
    local_guard[0] = local_clip[0];
    for (int i = 2; i < 6; ++i)
    {
        const PspFastPlane& wp = s_fast_guard_planes[i];
        PspFastPlane& lp = local_guard[i];
        lp.x = wp.x * m->right.x + wp.y * m->right.y + wp.z * m->right.z;
        lp.y = wp.x * m->up.x    + wp.y * m->up.y    + wp.z * m->up.z;
        lp.z = wp.x * m->at.x    + wp.y * m->at.y    + wp.z * m->at.z;
        lp.d = wp.x * m->pos.x   + wp.y * m->pos.y   + wp.z * m->pos.z + wp.d;
        lp.ax = fabsf(lp.x);
        lp.ay = fabsf(lp.y);
        lp.az = fabsf(lp.z);
    }
    psp_pack_simd_plane4(local_clip_s4, local_clip);
}

struct PspStaticProfileScope
{
    uint64_t start;
    uint32_t clip_start;
    bool active;
    PspStaticProfileScope() : start(0), active(s_render_profile && s_total_frames % 30u == 0)
    { clip_start = s_cur_stats.clip_us; if (active) start = platform_time_us(); }
    ~PspStaticProfileScope()
    { if (active) {
        s_cur_stats.static_total_us += (uint32_t)(platform_time_us() - start);
        s_cur_stats.static_clip_us += s_cur_stats.clip_us - clip_start;
    } }
};

class PspStaticMatBinder
{
    RwTexture* tex;
    const RwRGBA* mcol;
    bool mod_col;
    bool bound;
    unsigned int prev_depth_offset;
    __attribute__((noinline)) void bind_slow()
    {
        bound = true;
        bind_psp_raster_fast(tex ? tex->raster : NULL, tex ? tex->filterAddressing : 0);
        unsigned int offset = 0u;
        if (__builtin_expect(tex != NULL && tex->raster != NULL, 1))
        {
            const uint8_t dbf = ((const PspRasterWrap*)tex->raster)->depth_bias_flags;
            if (__builtin_expect(dbf != 0u, 0))
            {
                if (!s_render_states[rwRENDERSTATEZWRITEENABLE])
                {
                    if ((dbf & PSP_DEPTH_BIAS_LAMP_GLOW) &&
                        s_render_states[rwRENDERSTATEZTESTENABLE] &&
                        (uintptr_t)s_render_states[rwRENDERSTATESRCBLEND] == rwBLENDSRCALPHA &&
                        (uintptr_t)s_render_states[rwRENDERSTATEDESTBLEND] == rwBLENDONE)
                        offset = 8u;
                }
                else if ((dbf & PSP_DEPTH_BIAS_WALL_DECAL) &&
                         s_render_states[rwRENDERSTATEZTESTENABLE])
                {
                    offset = 8u;
                }
            }
        }
        if (__builtin_expect(offset != s_depth_offset, 0))
        {
            s_depth_offset = offset;
            sceGuDepthOffset(offset);
            if (offset)
            {
                static bool reported = false;
                if (!reported)
                {
                    platform_log("GU: bus-stop additive glow depth offset=+%u texture=%s", offset, tex->name);
                    reported = true;
                }
            }
        }
        set_hw_modulate(mod_col ? mcol : NULL);
    }
public:
    PspStaticMatBinder(RwTexture* t, const RwRGBA* c, bool mod)
        : tex(t), mcol(c), mod_col(mod), bound(false), prev_depth_offset(s_depth_offset) {}
    inline void bind()
    {
        if (__builtin_expect(!bound, 0)) bind_slow();
    }
    ~PspStaticMatBinder()
    {
        if (__builtin_expect(bound && s_depth_offset != prev_depth_offset, 0))
        {
            s_depth_offset = prev_depth_offset;
            sceGuDepthOffset(prev_depth_offset);
        }
    }
private:
    PspStaticMatBinder(const PspStaticMatBinder&);
    PspStaticMatBinder& operator=(const PspStaticMatBinder&);
};

static inline const PspGuVertex24& psp_static_vert_at(const PspStaticVertices& s, uint32_t i, const PspGuVertex24*)
{
    return s.v24(i);
}

static inline const PspGuVertex28& psp_static_vert_at(const PspStaticVertices& s, uint32_t i, const PspGuVertex28*)
{
    return s[i];
}

template <typename V>
__attribute__((noinline))
static void psp_process_static_guard_chunk_transformed(
    const PspStaticVertices& src, uint32_t v_off, uint32_t cnt, unsigned guard_mask,
    bool identity, const RwMatrix* ltm, const PspFastPlane* local_guard,
    const ScePspFMatrix4& psp_model, bool& model_loaded,
    uint32_t& hw_start, uint32_t& hw_end,
    size_t& clip_batch_start, size_t& clip_batch_verts,
    PspStaticMatBinder& mat_binder, bool time_clip)
{
    const V** const sv_ptrs = (const V**)psp_scratchpad()->chunk_sv_ptrs;
    uint8_t* const s_vout = psp_scratchpad()->chunk_vout;
    const PspStaticVertices svp = src + v_off;
    const V* const vbase = (const V*)svp.raw_vertices();
    const uint16_t* const vidx = svp.indices;

    // Transformed (non-identity) guardband-straddling chunk (called 14-20x/frame on props).
    const unsigned gmask = guard_mask & 0x3Du;
    uint8_t any_out = 0u;
    uint8_t all_out = (uint8_t)gmask;
    if (gmask == 1u)
    {
        const PspFastPlane lg0 = local_guard[0];
        if (vidx)
        {
            for (uint32_t vi = 0; vi < cnt; ++vi)
            {
                const V& v = vbase[vidx[vi]];
                sv_ptrs[vi] = &v;
                uint8_t oc = (uint8_t)((lg0.x * v.x + lg0.y * v.y + lg0.z * v.z + lg0.d) < 0.0f);
                s_vout[vi] = oc;
                any_out |= oc;
                all_out &= oc;
            }
        }
        else
        {
            for (uint32_t vi = 0; vi < cnt; ++vi)
            {
                const V& v = vbase[vi];
                sv_ptrs[vi] = &v;
                uint8_t oc = (uint8_t)((lg0.x * v.x + lg0.y * v.y + lg0.z * v.z + lg0.d) < 0.0f);
                s_vout[vi] = oc;
                any_out |= oc;
                all_out &= oc;
            }
        }
    }
    else
    {
        const PspFastPlane lg0 = local_guard[0];
        const PspFastPlane lg2 = local_guard[2];
        const PspFastPlane lg3 = local_guard[3];
        const PspFastPlane lg4 = local_guard[4];
        const PspFastPlane lg5 = local_guard[5];
        for (uint32_t vi = 0; vi < cnt; ++vi)
        {
            const V& v = vidx ? vbase[vidx[vi]] : vbase[vi];
            sv_ptrs[vi] = &v;
            const float lx = v.x, ly = v.y, lz = v.z;
            uint8_t oc = 0u;
            if ((gmask & 1u)  && (lg0.x * lx + lg0.y * ly + lg0.z * lz + lg0.d) < 0.0f) oc |= 1u;
            if ((gmask & 4u)  && (lg2.x * lx + lg2.y * ly + lg2.z * lz + lg2.d) < 0.0f) oc |= 4u;
            if ((gmask & 8u)  && (lg3.x * lx + lg3.y * ly + lg3.z * lz + lg3.d) < 0.0f) oc |= 8u;
            if ((gmask & 16u) && (lg4.x * lx + lg4.y * ly + lg4.z * lz + lg4.d) < 0.0f) oc |= 16u;
            if ((gmask & 32u) && (lg5.x * lx + lg5.y * ly + lg5.z * lz + lg5.d) < 0.0f) oc |= 32u;
            s_vout[vi] = oc;
            any_out |= oc;
            all_out &= oc;
        }
    }
    if (any_out == 0u)
    {
        if (hw_end == v_off && hw_end > hw_start) hw_end = v_off + cnt;
        else
        {
            if (hw_end > hw_start)
            {
                mat_binder.bind();
                flush_static_hw_run(src, hw_start, hw_end, identity, model_loaded, psp_model);
            }
            hw_start = v_off;
            hw_end = v_off + cnt;
        }
        return;
    }
    if (all_out != 0u)
    {
        if (hw_end > hw_start)
        {
            mat_binder.bind();
            flush_static_hw_run(src, hw_start, hw_end, identity, model_loaded, psp_model);
        }
        s_cur_stats.chunk_culled_tris += cnt / 3u;
        s_cur_stats.culled++;
        return;
    }

    mat_binder.bind();
    flush_static_hw_run(src, hw_start, hw_end, identity, model_loaded, psp_model);
    uint64_t t_clip0 = time_clip ? platform_time_us() : 0ULL;
    s_cur_stats.static_clip_tris += cnt / 3u;
    reserve_static_clip_batch((size_t)cnt * 3u, clip_batch_start, clip_batch_verts, identity, model_loaded);
    BfVertex* dst = s_clip_buf + s_clip_used;
    const size_t cap = CLIP_SCRATCH_VERTS - s_clip_used;
    size_t emitted = 0u;
    uint32_t clipped_cnt = 0u;
    const float mrx = ltm->right.x, mry = ltm->right.y, mrz = ltm->right.z;
    const float mux = ltm->up.x,    muy = ltm->up.y,    muz = ltm->up.z;
    const float max_ = ltm->at.x,   may = ltm->at.y,    maz = ltm->at.z;
    const float mpx = ltm->pos.x,   mpy = ltm->pos.y,   mpz = ltm->pos.z;
    const float mpx_rel = mpx - s_cam_pos.x;
    const float mpy_rel = mpy - s_cam_pos.y;
    const float mpz_rel = mpz - s_cam_pos.z;
    for (uint32_t vi = 0; vi < cnt; vi += 3)
    {
        const uint8_t o0 = s_vout[vi + 0];
        const uint8_t o1 = s_vout[vi + 1];
        const uint8_t o2 = s_vout[vi + 2];
        if ((o0 & o1 & o2) != 0u) continue;
        const uint8_t tmask = (uint8_t)(o0 | o1 | o2);
        if (tmask == 0u)
        {
            if (emitted + 3u > cap) break;
            for (uint32_t k = 0; k < 3; ++k)
            {
                const V& sv = *sv_ptrs[vi + k];
                BfVertex& dv = dst[emitted + k];
                dv.u = sv.u;
                dv.v = sv.v;
                dv.color = psp_pack_psp1_color(sv);
                dv.x = sv.x * mrx + sv.y * mux + sv.z * max_ + mpx_rel;
                dv.y = sv.x * mry + sv.y * muy + sv.z * may + mpy_rel;
                dv.z = sv.x * mrz + sv.y * muz + sv.z * maz + mpz_rel;
            }
            emitted += 3u;
        }
        else
        {
            BfVertex tri[3];
            for (uint32_t k = 0; k < 3; ++k)
            {
                const V& sv = *sv_ptrs[vi + k];
                BfVertex& dv = tri[k];
                dv.u = sv.u;
                dv.v = sv.v;
                dv.color = psp_pack_psp1_color(sv);
                dv.x = sv.x * mrx + sv.y * mux + sv.z * max_ + mpx;
                dv.y = sv.x * mry + sv.y * muy + sv.z * may + mpy;
                dv.z = sv.x * mrz + sv.y * muz + sv.z * maz + mpz;
            }
            BfVertex clipped_local[24];
            size_t ov = psp_clip_bf_tri_known_mask(
                s_guard_planes, (unsigned)tmask,
                tri, clipped_local, 24u, clipped_cnt);
            if (ov > 0u && emitted + ov <= cap)
            {
                psp_copy_verts_cam_rel(dst + emitted, clipped_local, ov, s_cam_pos);
                emitted += ov;
            }
        }
    }
    s_clip_used += emitted;
    clip_batch_verts += emitted;
    s_cur_stats.clipped_tris += clipped_cnt;
    if (time_clip) s_cur_stats.clip_us += (uint32_t)(platform_time_us() - t_clip0);
}

template <typename V>
__attribute__((noinline, cold, optimize("Os")))
static void psp_clip_static_near_and_side_chunk(
    const PspStaticVertices& src, uint32_t cnt, unsigned side_mask,
    bool identity, const ScePspFMatrix4& psp_model, bool& model_loaded,
    uint32_t& hw_start, uint32_t& hw_end,
    size_t& clip_batch_start, size_t& clip_batch_verts,
    PspStaticMatBinder& mat_binder, bool time_clip,
    const BfPlane* guard_planes, const PspFastPlane* fast_guard_planes,
    const float* world_anchor)
{
    const V** const sv_ptrs = (const V**)psp_scratchpad()->chunk_sv_ptrs;
    float* const s_near_d = psp_scratchpad()->chunk_near_d;
    uint8_t* const s_vout = psp_scratchpad()->chunk_vout;

    uint8_t front_side_any = 0u;
    for (uint32_t vi = 0; vi < cnt; ++vi)
    {
        if (s_near_d[vi] >= 0.0f)
        {
            const V& v = *sv_ptrs[vi];
            uint8_t sc = guard_side_outcode_planes(fast_guard_planes, side_mask, v.x, v.y, v.z);
            s_vout[vi] = sc;
            front_side_any |= sc;
        }
        else
        {
            s_vout[vi] = 0u;
        }
    }
    if (front_side_any != 0u)
    {
        uint8_t all_side = (uint8_t)side_mask;
        for (uint32_t vi = 0; vi < cnt; ++vi)
        {
            uint8_t sc;
            if (s_near_d[vi] >= 0.0f)
            {
                sc = s_vout[vi];
            }
            else
            {
                const V& v = *sv_ptrs[vi];
                sc = guard_side_outcode_planes(fast_guard_planes, side_mask, v.x, v.y, v.z);
            }
            s_vout[vi] = sc;
            all_side &= sc;
        }
        if (all_side != 0u)
        {
            if (hw_end > hw_start)
            {
                mat_binder.bind();
                flush_static_hw_run(src, hw_start, hw_end, identity, model_loaded, psp_model, world_anchor);
            }
            s_cur_stats.chunk_culled_tris += cnt / 3u;
            s_cur_stats.culled++;
            return;
        }
    }

    mat_binder.bind();
    flush_static_hw_run(src, hw_start, hw_end, identity, model_loaded, psp_model, world_anchor);
    uint64_t t_clip0 = time_clip ? platform_time_us() : 0ULL;
    s_cur_stats.static_clip_tris += cnt / 3u;
    reserve_static_clip_batch((size_t)cnt * 3u, clip_batch_start, clip_batch_verts, identity, model_loaded, world_anchor);

    BfVertex* dst = s_clip_buf + s_clip_used;
    size_t cap = CLIP_SCRATCH_VERTS - s_clip_used;
    size_t emitted = 0;
    uint32_t clipped_cnt = 0;
    for (uint32_t vi = 0; vi < cnt; vi += 3)
    {
        float d0 = s_near_d[vi + 0];
        float d1 = s_near_d[vi + 1];
        float d2 = s_near_d[vi + 2];
        unsigned o0 = d0 < 0.0f;
        unsigned o1 = d1 < 0.0f;
        unsigned o2 = d2 < 0.0f;
        if (o0 & o1 & o2) continue;

        if (front_side_any != 0u)
        {
            uint8_t s0 = s_vout[vi + 0];
            uint8_t s1 = s_vout[vi + 1];
            uint8_t s2 = s_vout[vi + 2];
            if ((s0 & s1 & s2) != 0u) continue;
        }

        if (!(o0 | o1 | o2))
        {
            uint8_t smask = front_side_any ? (uint8_t)(s_vout[vi + 0] | s_vout[vi + 1] | s_vout[vi + 2]) : 0u;
            if (smask == 0u)
            {
                if (emitted + 3u > cap) break;
                psp_copy_psp1_to_bf(*sv_ptrs[vi + 0], dst[emitted + 0]);
                psp_copy_psp1_to_bf(*sv_ptrs[vi + 1], dst[emitted + 1]);
                psp_copy_psp1_to_bf(*sv_ptrs[vi + 2], dst[emitted + 2]);
                emitted += 3u;
            }
            else
            {
                emitted += psp_clip_psp1_tri_masked_to_bf(
                    guard_planes, (unsigned)smask,
                    *sv_ptrs[vi + 0], *sv_ptrs[vi + 1], *sv_ptrs[vi + 2],
                    dst + emitted, cap - emitted, clipped_cnt);
            }
        }
        else
        {
            const V* sv[3] = { sv_ptrs[vi + 0], sv_ptrs[vi + 1], sv_ptrs[vi + 2] };
            const float td[3] = { d0, d1, d2 };
            BfVertex poly[4];
            uint8_t p_sc[4];
            int pn = 0;
            int prev = 2;
            float pd = td[2];
            for (int cur = 0; cur < 3; ++cur)
            {
                float cd = td[cur];
                if ((pd < 0.0f) != (cd < 0.0f))
                {
                    BfVertex iv = psp_ordered_interp_psp1(*sv[prev], *sv[cur], pd, cd);
                    if (pn < 4)
                    {
                        p_sc[pn] = guard_side_outcode_planes(fast_guard_planes, side_mask, iv.x, iv.y, iv.z);
                        poly[pn++] = iv;
                    }
                }
                if (cd >= 0.0f && pn < 4)
                {
                    p_sc[pn] = front_side_any ? s_vout[vi + cur] : 0u;
                    psp_copy_psp1_to_bf(*sv[cur], poly[pn]);
                    ++pn;
                }
                prev = cur;
                pd = cd;
            }
            if (pn >= 3)
            {
                uint8_t p_any = 0u;
                uint8_t p_all = (uint8_t)side_mask;
                for (int k = 0; k < pn; ++k)
                {
                    p_any |= p_sc[k];
                    p_all &= p_sc[k];
                }
                if (p_all != 0u) continue;
                ++clipped_cnt;
                if (p_any == 0u)
                {
                    size_t need_v = (pn == 4) ? 6u : 3u;
                    if (emitted + need_v > cap) break;
                    dst[emitted++] = poly[0];
                    dst[emitted++] = poly[1];
                    dst[emitted++] = poly[2];
                    if (pn == 4)
                    {
                        dst[emitted++] = poly[0];
                        dst[emitted++] = poly[2];
                        dst[emitted++] = poly[3];
                    }
                }
                else
                {
                    BfVertex buffers[2][12];
                    for (int k = 0; k < pn; ++k) buffers[0][k] = poly[k];
                    emitted += psp_clip_bf_poly_masked_tail(
                        guard_planes, (unsigned)p_any, 2u,
                        buffers, pn, 0, dst + emitted, cap - emitted);
                }
            }
        }
    }
    s_clip_used += emitted;
    clip_batch_verts += emitted;
    s_cur_stats.clipped_tris += clipped_cnt;
    if (time_clip) s_cur_stats.clip_us += (uint32_t)(platform_time_us() - t_clip0);
}

template <typename V>
__attribute__((noinline))
static void psp_process_static_guard_chunk_multi(
    const PspStaticVertices& src, uint32_t v_off, uint32_t cnt, unsigned guard_mask,
    bool identity, const ScePspFMatrix4& psp_model, bool& model_loaded,
    uint32_t& hw_start, uint32_t& hw_end,
    size_t& clip_batch_start, size_t& clip_batch_verts,
    PspStaticMatBinder& mat_binder, bool time_clip,
    const BfPlane* guard_planes, const PspFastPlane* fast_guard_planes,
    const float* world_anchor)
{
    const V** const sv_ptrs = (const V**)psp_scratchpad()->chunk_sv_ptrs;
    float* const s_near_d = psp_scratchpad()->chunk_near_d;
    uint8_t* const s_vout = psp_scratchpad()->chunk_vout;
    const BfPlane& near_pl = guard_planes[0];
    const float npx = near_pl.x, npy = near_pl.y, npz = near_pl.z, npd = near_pl.d;
    const PspStaticVertices svp = src + v_off;
    const V* const vbase = (const V*)svp.raw_vertices();
    const uint16_t* const vidx = svp.indices;

    // Multi-plane guardband check directly on float32 vertices (near-first, zero copy if clean!).
    const unsigned gmask = guard_mask & 0x3Du;
    const unsigned side_mask = gmask & 0x3Cu;
    unsigned any_near_neg = 0u;
    unsigned any_near_pos = 0u;
    bool cached_ptrs = false;
    if (gmask & 1u)
    {
        cached_ptrs = true;
        for (uint32_t vi = 0; vi < cnt; ++vi)
        {
            const V& v = vidx ? vbase[vidx[vi]] : vbase[vi];
            sv_ptrs[vi] = &v;
            float d = npx * v.x + npy * v.y + npz * v.z + npd;
            s_near_d[vi] = d;
            unsigned neg = (d < 0.0f);
            any_near_neg |= neg;
            any_near_pos |= (neg ^ 1u);
        }
        if (!any_near_pos)
        {
            if (hw_end > hw_start)
            {
                mat_binder.bind();
                flush_static_hw_run(src, hw_start, hw_end, identity, model_loaded, psp_model, world_anchor);
            }
            s_cur_stats.chunk_culled_tris += cnt / 3u;
            s_cur_stats.culled++;
            return;
        }
    }

    if (!any_near_neg)
    {
        const PspFastPlane gp2 = fast_guard_planes[2];
        const PspFastPlane gp3 = fast_guard_planes[3];
        const PspFastPlane gp4 = fast_guard_planes[4];
        const PspFastPlane gp5 = fast_guard_planes[5];
        uint8_t any_out = 0u;
        uint8_t all_out = (uint8_t)side_mask;
        for (uint32_t vi = 0; vi < cnt; ++vi)
        {
            const V* vp = cached_ptrs ? sv_ptrs[vi] : (vidx ? &vbase[vidx[vi]] : &vbase[vi]);
            sv_ptrs[vi] = vp;
            const float vx = vp->x, vy = vp->y, vz = vp->z;
            uint8_t oc = 0u;
            if ((side_mask & 4u)  && (gp2.x * vx + gp2.y * vy + gp2.z * vz + gp2.d) < 0.0f) oc |= 4u;
            if ((side_mask & 8u)  && (gp3.x * vx + gp3.y * vy + gp3.z * vz + gp3.d) < 0.0f) oc |= 8u;
            if ((side_mask & 16u) && (gp4.x * vx + gp4.y * vy + gp4.z * vz + gp4.d) < 0.0f) oc |= 16u;
            if ((side_mask & 32u) && (gp5.x * vx + gp5.y * vy + gp5.z * vz + gp5.d) < 0.0f) oc |= 32u;
            s_vout[vi] = oc;
            any_out |= oc;
            all_out &= oc;
        }
        if (any_out == 0u)
        {
            if (hw_end == v_off && hw_end > hw_start) hw_end = v_off + cnt;
            else
            {
                if (hw_end > hw_start)
                {
                    mat_binder.bind();
                    flush_static_hw_run(src, hw_start, hw_end, identity, model_loaded, psp_model, world_anchor);
                }
                hw_start = v_off;
                hw_end = v_off + cnt;
            }
            return;
        }
        if (all_out != 0u)
        {
            if (hw_end > hw_start)
            {
                mat_binder.bind();
                flush_static_hw_run(src, hw_start, hw_end, identity, model_loaded, psp_model, world_anchor);
            }
            s_cur_stats.chunk_culled_tris += cnt / 3u;
            s_cur_stats.culled++;
            return;
        }

        mat_binder.bind();
        flush_static_hw_run(src, hw_start, hw_end, identity, model_loaded, psp_model, world_anchor);
        uint64_t t_clip0 = time_clip ? platform_time_us() : 0ULL;
        s_cur_stats.static_clip_tris += cnt / 3u;
        reserve_static_clip_batch((size_t)cnt * 3u, clip_batch_start, clip_batch_verts, identity, model_loaded, world_anchor);
        BfVertex* dst = s_clip_buf + s_clip_used;
        size_t cap = CLIP_SCRATCH_VERTS - s_clip_used;
        size_t emitted = 0;
        uint32_t clipped_cnt = 0;
        for (uint32_t vi = 0; vi < cnt; vi += 3)
        {
            uint8_t o0 = s_vout[vi + 0];
            uint8_t o1 = s_vout[vi + 1];
            uint8_t o2 = s_vout[vi + 2];
            if ((o0 & o1 & o2) != 0u) continue;
            uint8_t tmask = (uint8_t)(o0 | o1 | o2);
            if (tmask == 0u)
            {
                if (emitted + 3u > cap) break;
                psp_copy_psp1_to_bf(*sv_ptrs[vi + 0], dst[emitted + 0]);
                psp_copy_psp1_to_bf(*sv_ptrs[vi + 1], dst[emitted + 1]);
                psp_copy_psp1_to_bf(*sv_ptrs[vi + 2], dst[emitted + 2]);
                emitted += 3u;
            }
            else
            {
                emitted += psp_clip_psp1_tri_masked_to_bf(
                    guard_planes, (unsigned)tmask,
                    *sv_ptrs[vi + 0], *sv_ptrs[vi + 1], *sv_ptrs[vi + 2],
                    dst + emitted, cap - emitted, clipped_cnt);
            }
        }
        s_clip_used += emitted;
        clip_batch_verts += emitted;
        s_cur_stats.clipped_tris += clipped_cnt;
        if (time_clip) s_cur_stats.clip_us += (uint32_t)(platform_time_us() - t_clip0);
        return;
    }

    // Chunk genuinely crosses near_z and at least one side guard plane (kept out-of-line for I-cache).
    psp_clip_static_near_and_side_chunk<V>(
        src, cnt, side_mask, identity, psp_model, model_loaded,
        hw_start, hw_end, clip_batch_start, clip_batch_verts, mat_binder, time_clip,
        guard_planes, fast_guard_planes, world_anchor);
}

template <typename V>
__attribute__((noinline))
static void psp_process_static_guard_chunk(
    const PspStaticVertices& src, uint32_t v_off, uint32_t cnt, unsigned guard_mask,
    bool identity, const RwMatrix* ltm, const PspFastPlane* local_guard,
    const ScePspFMatrix4& psp_model, bool& model_loaded,
    uint32_t& hw_start, uint32_t& hw_end,
    size_t& clip_batch_start, size_t& clip_batch_verts,
    PspStaticMatBinder& mat_binder, bool time_clip,
    const BfPlane* guard_planes, const PspFastPlane* fast_guard_planes,
    const float* world_anchor)
{
    if (!identity && ltm)
    {
        psp_process_static_guard_chunk_transformed<V>(
            src, v_off, cnt, guard_mask, identity, ltm, local_guard, psp_model,
            model_loaded, hw_start, hw_end, clip_batch_start, clip_batch_verts,
            mat_binder, time_clip);
        return;
    }
    if (guard_mask != 1u)
    {
        psp_process_static_guard_chunk_multi<V>(
            src, v_off, cnt, guard_mask, identity, psp_model,
            model_loaded, hw_start, hw_end, clip_batch_start, clip_batch_verts,
            mat_binder, time_clip, guard_planes, fast_guard_planes, world_anchor);
        return;
    }

    const V** const sv_ptrs = (const V**)psp_scratchpad()->chunk_sv_ptrs;
    float* const s_near_d = psp_scratchpad()->chunk_near_d;
    const BfPlane& near_pl = guard_planes[0];
    const float npx = near_pl.x, npy = near_pl.y, npz = near_pl.z, npd = near_pl.d;
    const PspStaticVertices svp = src + v_off;
    const V* const vbase = (const V*)svp.raw_vertices();
    const uint16_t* const vidx = svp.indices;

    // Fast identity near-plane path (all JSP environment geometry crossing near_z).
    unsigned any_neg = 0u;
    unsigned any_pos = 0u;
    if (vidx)
    {
        for (uint32_t vi = 0; vi < cnt; ++vi)
        {
            const V& v = vbase[vidx[vi]];
            sv_ptrs[vi] = &v;
            float d = npx * v.x + npy * v.y + npz * v.z + npd;
            s_near_d[vi] = d;
            unsigned neg = (d < 0.0f);
            any_neg |= neg;
            any_pos |= (neg ^ 1u);
        }
    }
    else
    {
        for (uint32_t vi = 0; vi < cnt; ++vi)
        {
            const V& v = vbase[vi];
            sv_ptrs[vi] = &v;
            float d = npx * v.x + npy * v.y + npz * v.z + npd;
            s_near_d[vi] = d;
            unsigned neg = (d < 0.0f);
            any_neg |= neg;
            any_pos |= (neg ^ 1u);
        }
    }
    if (!any_neg)
    {
        if (hw_end == v_off && hw_end > hw_start) hw_end = v_off + cnt;
        else
        {
            if (hw_end > hw_start)
            {
                mat_binder.bind();
                flush_static_hw_run(src, hw_start, hw_end, identity, model_loaded, psp_model, world_anchor);
            }
            hw_start = v_off;
            hw_end = v_off + cnt;
        }
        return;
    }
    if (!any_pos)
    {
        if (hw_end > hw_start)
        {
            mat_binder.bind();
            flush_static_hw_run(src, hw_start, hw_end, identity, model_loaded, psp_model, world_anchor);
        }
        s_cur_stats.chunk_culled_tris += cnt / 3u;
        s_cur_stats.culled++;
        return;
    }

    mat_binder.bind();
    flush_static_hw_run(src, hw_start, hw_end, identity, model_loaded, psp_model, world_anchor);
    uint64_t t_clip0 = time_clip ? platform_time_us() : 0ULL;
    s_cur_stats.static_clip_tris += cnt / 3u;
    reserve_static_clip_batch((size_t)cnt * 2u, clip_batch_start, clip_batch_verts, identity, model_loaded, world_anchor);

    BfVertex* dst = s_clip_buf + s_clip_used;
    const size_t cap = CLIP_SCRATCH_VERTS - s_clip_used;
    size_t emitted = 0;
    uint32_t clipped_cnt = 0;
    for (uint32_t vi = 0; vi < cnt; vi += 3)
    {
        float d0 = s_near_d[vi + 0];
        float d1 = s_near_d[vi + 1];
        float d2 = s_near_d[vi + 2];
        unsigned o0 = d0 < 0.0f;
        unsigned o1 = d1 < 0.0f;
        unsigned o2 = d2 < 0.0f;
        if (o0 & o1 & o2) continue;
        if (!(o0 | o1 | o2))
        {
            if (emitted + 3u > cap) break;
            psp_copy_psp1_to_bf(*sv_ptrs[vi + 0], dst[emitted + 0]);
            psp_copy_psp1_to_bf(*sv_ptrs[vi + 1], dst[emitted + 1]);
            psp_copy_psp1_to_bf(*sv_ptrs[vi + 2], dst[emitted + 2]);
            emitted += 3;
        }
        else
        {
            size_t ov = psp_clip_psp1_tri_single_known_d(
                sv_ptrs[vi + 0], sv_ptrs[vi + 1], sv_ptrs[vi + 2],
                d0, d1, d2, dst + emitted, cap - emitted);
            if (ov > 0u)
            {
                emitted += ov;
                ++clipped_cnt;
            }
        }
    }
    s_clip_used += emitted;
    clip_batch_verts += emitted;
    s_cur_stats.clipped_tris += clipped_cnt;
    if (time_clip) s_cur_stats.clip_us += (uint32_t)(platform_time_us() - t_clip0);
}

__attribute__((noinline, cold, optimize("Os")))
static void psp_process_static_guard_chunk_v28(
    const PspStaticVertices& src, uint32_t v_off, uint32_t cnt, unsigned guard_mask,
    bool identity, const RwMatrix* ltm, const PspFastPlane* local_guard,
    const ScePspFMatrix4& psp_model, bool& model_loaded,
    uint32_t& hw_start, uint32_t& hw_end,
    size_t& clip_batch_start, size_t& clip_batch_verts,
    PspStaticMatBinder& mat_binder, bool time_clip)
{
    // Compact cold -Os fallback for legacy 28-byte PSP1 v1..v3 static archives.
    // Avoids instantiating a second 22 KiB -O2 copy of psp_process_static_guard_chunk.
    const PspGuVertex28** const sv_ptrs = (const PspGuVertex28**)psp_scratchpad()->chunk_sv_ptrs;
    uint8_t* const s_vout = psp_scratchpad()->chunk_vout;
    const PspStaticVertices svp = src + v_off;
    const bool use_world = identity || !ltm;
    const PspFastPlane* const test_planes = use_world ? s_fast_guard_planes : local_guard;

    uint8_t any_out = 0u;
    for (uint32_t vi = 0; vi < cnt; ++vi)
    {
        const PspGuVertex28& v = svp[vi];
        sv_ptrs[vi] = &v;
        uint8_t om = 0u;
        for (unsigned p = 0u; p < 6u; ++p)
        {
            if (!(guard_mask & (1u << p))) continue;
            const PspFastPlane& pl = test_planes[p];
            if (pl.x * v.x + pl.y * v.y + pl.z * v.z + pl.d < 0.0f)
                om |= (uint8_t)(1u << p);
        }
        s_vout[vi] = om;
        any_out |= om;
    }

    if (any_out == 0u)
    {
        if (hw_end == v_off && hw_end > hw_start) hw_end = v_off + cnt;
        else
        {
            if (hw_end > hw_start)
            {
                mat_binder.bind();
                flush_static_hw_run(src, hw_start, hw_end, identity, model_loaded, psp_model);
            }
            hw_start = v_off;
            hw_end = v_off + cnt;
        }
        return;
    }

    bool any_visible = false;
    for (uint32_t vi = 0; vi < cnt; vi += 3)
    {
        if ((s_vout[vi] & s_vout[vi + 1] & s_vout[vi + 2]) == 0u)
        {
            any_visible = true;
            break;
        }
    }
    if (!any_visible)
    {
        s_cur_stats.chunk_culled_tris += cnt / 3u;
        s_cur_stats.culled++;
        return;
    }

    mat_binder.bind();
    flush_static_hw_run(src, hw_start, hw_end, identity, model_loaded, psp_model);
    uint64_t t_clip0 = time_clip ? platform_time_us() : 0ULL;
    s_cur_stats.static_clip_tris += cnt / 3u;
    const size_t reserve = (size_t)cnt * 3u;
    if (clip_batch_verts == 0)
    {
        s_clip_used = (s_clip_used + 1u) & ~(size_t)1u;
        if (s_clip_used + reserve > CLIP_SCRATCH_VERTS)
        {
            flush_gu_midframe();
            model_loaded = false;
        }
        clip_batch_start = s_clip_used;
    }
    else if (s_clip_used + reserve > CLIP_SCRATCH_VERTS)
    {
        flush_static_clip_batch(clip_batch_start, clip_batch_verts, identity, model_loaded);
        flush_gu_midframe();
        model_loaded = false;
        clip_batch_start = s_clip_used;
    }

    BfVertex* dst = s_clip_buf + s_clip_used;
    const size_t cap = CLIP_SCRATCH_VERTS - s_clip_used;
    size_t emitted = 0u;
    uint32_t clipped_cnt = 0u;
    for (uint32_t vi = 0; vi < cnt; vi += 3)
    {
        const uint8_t o0 = s_vout[vi + 0];
        const uint8_t o1 = s_vout[vi + 1];
        const uint8_t o2 = s_vout[vi + 2];
        if ((o0 & o1 & o2) != 0u) continue;
        const uint8_t tmask = (uint8_t)(o0 | o1 | o2);
        BfVertex tri[3];
        for (uint32_t k = 0; k < 3; ++k)
        {
            const PspGuVertex28& sv = *sv_ptrs[vi + k];
            BfVertex& dv = tri[k];
            dv.u = sv.u;
            dv.v = sv.v;
            dv.color = psp_pack_psp1_color(sv);
            if (use_world)
            {
                dv.x = sv.x; dv.y = sv.y; dv.z = sv.z;
            }
            else
            {
                dv.x = sv.x * ltm->right.x + sv.y * ltm->up.x + sv.z * ltm->at.x + ltm->pos.x;
                dv.y = sv.x * ltm->right.y + sv.y * ltm->up.y + sv.z * ltm->at.y + ltm->pos.y;
                dv.z = sv.x * ltm->right.z + sv.y * ltm->up.z + sv.z * ltm->at.z + ltm->pos.z;
            }
        }
        if (tmask == 0u)
        {
            if (emitted + 3u > cap) break;
            dst[emitted + 0u] = tri[0];
            dst[emitted + 1u] = tri[1];
            dst[emitted + 2u] = tri[2];
            emitted += 3u;
        }
        else
        {
            emitted += psp_clip_bf_tri_known_mask(
                s_guard_planes, (unsigned)tmask,
                tri, dst + emitted, cap - emitted, clipped_cnt);
        }
    }
    s_clip_used += emitted;
    clip_batch_verts += emitted;
    s_cur_stats.clipped_tris += clipped_cnt;
    if (time_clip) s_cur_stats.clip_us += (uint32_t)(platform_time_us() - t_clip0);
}

static RwFrame* gu_find_child_hier_cb(RwFrame* frame, void* data)
{
    RpHAnimHierarchy* h = RpHAnimFrameGetHierarchy(frame);
    if (h)
    {
        *(RpHAnimHierarchy**)data = h;
        return NULL;
    }
    RwFrameForAllChildren(frame, gu_find_child_hier_cb, data);
    return (*(RpHAnimHierarchy**)data) ? NULL : frame;
}

static RpHAnimHierarchy* gu_get_atomic_hierarchy(RpAtomic* atomic)
{
    if (!atomic || !atomic->object.object.parent) return NULL;
    RwFrame* frame = (RwFrame*)atomic->object.object.parent;
    RpHAnimHierarchy* h = RpHAnimFrameGetHierarchy(frame);
    if (h) return h;
    gu_find_child_hier_cb(frame, &h);
    if (!h)
    {
        RwFrame* root = RwFrameGetRoot(frame);
        if (root && root != frame)
        {
            gu_find_child_hier_cb(root, &h);
        }
    }
    return h;
}

__attribute__((optimize("Os")))
static void ensure_skin_bone_bounds(PspGeometryWrap* gw)
{
    if (!gw || gw->skin_morph_dynamic || gw->skin_bone_bounds || !gw->skin) return;
    RpGeometry* geom = &gw->geom;
    RpSkin* skin = gw->skin;
    const RwUInt32 num_verts = (RwUInt32)geom->numVertices;
    const bool has_hw =
        ((gw->skin_hw_verts && gw->skin_hw_bones >= 1 && gw->skin_hw_bones <= 8) ||
         (gw->skin_hw_batch_verts && gw->skin_hw_batches && gw->skin_hw_batch_count));
    if (!has_hw || num_verts == 0 || skin->numBones < 1 || skin->numBones > 64 ||
        !geom->morphTarget || !geom->morphTarget[0].verts ||
        !skin->vertexBoneIndices || !skin->vertexBoneWeights)
        return;

    PspSkinBoneBox* bbounds = (PspSkinBoneBox*)RwMalloc((size_t)skin->numBones * sizeof(PspSkinBoneBox));
    if (bbounds)
    {
        psp_skin_compute_bone_bounds(
            bbounds, (uint32_t)skin->numBones, (uint32_t)num_verts,
            geom->morphTarget[0].verts,
            (const uint32_t*)skin->vertexBoneIndices,
            (const float*)skin->vertexBoneWeights);
        gw->skin_bone_bounds = bbounds;
    }
}

static void build_skin_hw_batches(PspGeometryWrap* gw, const uint16_t* indices,
                                   const uint32_t* offsets, const uint32_t* counts,
                                   unsigned materials, unsigned total_indices)
{
    RpGeometry* geom = &gw->geom;
    RpSkin* skin = gw->skin;
    if (gw->skin_morph_dynamic || !skin || !skin->numBones || skin->numBones > 64 ||
        !skin->vertexBoneIndices || !skin->vertexBoneWeights || !gw->skin_baked_colors ||
        !geom->morphTarget || !geom->morphTarget[0].verts ||
        total_indices > 65535u ||
        (!s_skin_submit_optimized && total_indices > (512u * 1024u) / 56u)) return;
    uint8_t compact[8];
    if (psp_skin_build_palette(compact, skin->numBones, geom->numVertices,
            skin->vertexBoneIndices, (const float*)skin->vertexBoneWeights)) return;

    uint64_t* masks = (uint64_t*)RwMalloc((size_t)geom->numVertices * sizeof(uint64_t));
    if (!masks) return;
    for (unsigned v = 0; v < (unsigned)geom->numVertices; ++v)
        masks[v] = psp_skin_vertex_mask(skin->numBones, skin->vertexBoneIndices[v],
                                       (const float*)&skin->vertexBoneWeights[v]);
    unsigned batch_count = 0;
    for (unsigned mi = 0; mi < materials; ++mi)
    {
        if (!counts[mi]) continue;
        unsigned n = psp_skin_plan_batches(NULL, 0, indices, offsets[mi], counts[mi], masks, mi);
        if (!n) { RwFree(masks); return; }
        batch_count += n;
    }
    PspSkinHwBatch* batches = (PspSkinHwBatch*)RwMalloc((size_t)batch_count * sizeof(PspSkinHwBatch));
    uint16_t* remap = s_skin_submit_optimized
        ? (uint16_t*)RwMalloc((size_t)geom->numVertices * sizeof(uint16_t)) : NULL;
    if (!batches || (s_skin_submit_optimized && !remap))
    {
        if (batches) RwFree(batches);
        if (remap) RwFree(remap);
        RwFree(masks);
        return;
    }
    unsigned cursor = 0;
    for (unsigned mi = 0; mi < materials; ++mi)
    {
        if (!counts[mi]) continue;
        cursor += psp_skin_plan_batches(batches + cursor, batch_count - cursor,
                                        indices, offsets[mi], counts[mi], masks, mi);
    }
    RwFree(masks);
    if (s_skin_submit_optimized)
        for (unsigned bi = 1; bi < batch_count; ++bi)
            psp_skin_stabilize_palette(batches[bi].bones, batches[bi].bone_count,
                                      batches[bi-1].bones, batches[bi-1].bone_count);
    // One immutable allocation contains aligned vertex and local uint16 index
    // ranges for each palette. Never merge across a palette/material boundary.
    // GU_WEIGHT_8BIT + float32 UV/XYZ cuts GE skin vertex traffic by up to 42.9%
    // with zero bone-matrix quantization or GE UV scale/offset state flushes.
    const bool use_w8 = s_skin_submit_optimized && s_skin_w8_enabled;
    size_t bytes = s_skin_submit_optimized ? 0 : (size_t)total_indices * 56u;
    for (unsigned bi = 0; bi < batch_count; ++bi)
    {
        PspSkinHwBatch& batch = batches[bi];
        batch.vertex_offset = batch.first * 56u;
        batch.index_offset = 0;
        batch.vertex_count = batch.count;
        if (!s_skin_submit_optimized) continue;
        memset(remap, 0xFF, (size_t)geom->numVertices * sizeof(uint16_t));
        unsigned unique = 0;
        for (unsigned i = batch.first; i < batch.first + batch.count; ++i)
            if (remap[indices[i]] == 0xFFFFu) remap[indices[i]] = (uint16_t)unique++;
        batch.vertex_count = unique;
        batch.vertex_offset = (uint32_t)bytes;
        const size_t vstride = use_w8 ? (size_t)psp_skin_w8_stride(batch.bone_count)
                                      : (size_t)(24u + batch.bone_count * 4u);
        bytes += ((size_t)unique * vstride + 15u) & ~(size_t)15u;
        batch.index_offset = (uint32_t)bytes;
        bytes += ((size_t)batch.count * sizeof(uint16_t) + 15u) & ~(size_t)15u;
    }
    uint8_t* vertices = bytes <= 512u * 1024u ? (uint8_t*)RwMalloc(bytes) : NULL;
    if (!vertices)
    {
        if (remap) RwFree(remap);
        RwFree(batches);
        return;
    }
    for (unsigned bi = 0; bi < batch_count; ++bi)
    {
        const PspSkinHwBatch& batch = batches[bi];
        const unsigned weights = s_skin_submit_optimized ? batch.bone_count : 8u;
        const unsigned w_bytes = use_w8 ? psp_skin_w8_tail_off(weights) : (weights * 4u);
        const unsigned stride = 24u + w_bytes;
        unsigned unique = 0;
        if (remap) memset(remap, 0xFF, (size_t)geom->numVertices * sizeof(uint16_t));
        for (unsigned i = batch.first; i < batch.first + batch.count; ++i)
        {
            unsigned vi = indices[i];
            unsigned dst = i - batch.first;
            if (remap)
            {
                const bool seen = remap[vi] != 0xFFFFu;
                if (!seen) remap[vi] = (uint16_t)unique++;
                ((uint16_t*)(vertices + batch.index_offset))[dst] = remap[vi];
                if (seen) continue;
                dst = remap[vi];
            }
            uint8_t* vertex = vertices + batch.vertex_offset + (size_t)dst * stride;
            const float u = geom->texCoords[0] ? geom->texCoords[0][vi].u : 0.0f;
            const float v = geom->texCoords[0] ? geom->texCoords[0][vi].v : 0.0f;
            const uint32_t col = gw->skin_baked_colors[vi];
            const RwV3d& p = geom->morphTarget[0].verts[vi];
            float wf[8];
            psp_skin_palette_weights(wf, batch.bone_count, batch.bones,
                skin->numBones, skin->vertexBoneIndices[vi], (const float*)&skin->vertexBoneWeights[vi]);
            memset(vertex, 0, w_bytes);
            if (use_w8)
                psp_skin_quantize_weights_u8(wf, weights, vertex);
            else
                memcpy(vertex, wf, (size_t)batch.bone_count * sizeof(float));
            BfVertex* tail = (BfVertex*)(vertex + w_bytes);
            tail->u = u;
            tail->v = v;
            tail->color = col;
            tail->x = p.x;
            tail->y = p.y;
            tail->z = p.z;
        }
    }
    if (remap) RwFree(remap);
    sceKernelDcacheWritebackRange(vertices, bytes);
    gw->skin_hw_batches = batches;
    gw->skin_hw_batch_verts = vertices;
    gw->skin_hw_batch_count = batch_count;
    gw->skin_hw_compact = use_w8 ? 2u : 0u;
}

static uint32_t s_skin_prewarm_baked = 0u;
static uint32_t s_skin_prewarm_built = 0u;

__attribute__((noinline, cold, optimize("Os")))
void build_skin_cache(PspGeometryWrap* gw);
static void build_skin_split_cache(PspGeometryWrap* gw);

void build_skin_cache(PspGeometryWrap* gw)
{
    if (gw->skin_cache_ready) return;
    gw->skin_cache_ready = 1;

    RpGeometry* geom = &gw->geom;
    RwUInt32 num_verts = (RwUInt32)geom->numVertices;
    if (num_verts == 0) return;

    // Zero-cost O(1) bind path for offline-baked PSK1 v1 (float weights),
    // PSK1 v3 (GU_WEIGHT_8BIT + float32 UV/XYZ + slot-permuted bones), and
    // PSK1 v4 (GU_WEIGHT_8BIT + global UV16 + col5551 + XYZ16, pos_scale=16.0f).
    // Legacy per-geom PSK1 v2 is intentionally skipped.
    if (!gw->skin_morph_dynamic && s_skin_submit_optimized && gw->psp_baked_skin && gw->skin)
    {
        const PspBakedSkinHeader* bh = (const PspBakedSkinHeader*)gw->psp_baked_skin;
        if (bh->version == PSP_BAKED_SKIN_VERSION ||
            (bh->version == PSP_BAKED_SKIN_VERSION_W8 && s_skin_w8_enabled) ||
            bh->version == PSP_BAKED_SKIN_VERSION_Q16)
        {
            uint8_t* base = (uint8_t*)gw->psp_baked_skin;
            gw->skin_baked_colors = (uint32_t*)(base + bh->baked_colors_off);
            gw->skin_bone_bounds = (PspSkinBoneBox*)(base + bh->bone_bounds_off);
            gw->skin_inv_binds_psp = (ScePspFMatrix4*)(base + bh->inv_binds_off);
            gw->skin_hw_batches = (PspSkinHwBatch*)(base + bh->batches_off);
            gw->skin_hw_batch_verts = (void*)(base + bh->payload_off);
            gw->skin_hw_batch_count = bh->batch_count;
            gw->skin_hw_used_mask = bh->used_mask;
            gw->skin_cache_from_baked = 1;
            if (bh->version == PSP_BAKED_SKIN_VERSION_Q16)
            {
                gw->skin_hw_compact = 3u;
                return;
            }
            gw->skin_hw_compact = (bh->version == PSP_BAKED_SKIN_VERSION_W8) ? 2u : 0u;
            build_skin_split_cache(gw);
            return;
        }
    }

    const RwV3d* src_nrm = geom->morphTarget ? geom->morphTarget[0].normals : NULL;
    const RwRGBA* src_col = geom->preLitLum;
    const bool use_dyn_light = (geom->flags & rpGEOMETRYLIGHT) != 0;

    uint32_t* baked = (uint32_t*)RwMalloc((size_t)num_verts * sizeof(uint32_t));
    if (baked)
    {
        for (RwUInt32 i = 0; i < num_verts; ++i)
        {
            uint32_t cr = src_col ? (uint32_t)src_col[i].red   : 255u;
            uint32_t cg = src_col ? (uint32_t)src_col[i].green : 255u;
            uint32_t cb = src_col ? (uint32_t)src_col[i].blue  : 255u;
            uint32_t ca = src_col ? (uint32_t)src_col[i].alpha : 255u;
            if (use_dyn_light)
            {
                float ndotl = 0.65f;
                if (src_nrm)
                {
                    const RwV3d& n = src_nrm[i];
                    float d = n.x * 0.28f + n.y * 0.82f + n.z * 0.50f;
                    if (d < 0.0f) d = 0.0f;
                    ndotl = 0.58f + 0.42f * d;
                }
                uint32_t lit = (uint32_t)(ndotl * 255.0f + 0.5f);
                if (lit > 255u) lit = 255u;
                if (src_col)
                {
                    cr += lit; if (cr > 255u) cr = 255u;
                    cg += lit; if (cg > 255u) cg = 255u;
                    cb += lit; if (cb > 255u) cb = 255u;
                }
                else
                {
                    cr = cg = cb = lit;
                }
            }
            baked[i] = cr | (cg << 8) | (cb << 16) | (ca << 24);
        }
        gw->skin_baked_colors = baked;
    }

    if (geom->triangles && geom->numTriangles > 0 && geom->matList.numMaterials > 0 && geom->matList.materials)
    {
        const uint32_t num_mats = (uint32_t)geom->matList.numMaterials;
        const RwInt32 num_tris = geom->numTriangles;
        const RpTriangle* tris = geom->triangles;

        uint32_t* counts = (uint32_t*)RwCalloc(num_mats, sizeof(uint32_t));
        uint32_t* offsets = (uint32_t*)RwCalloc(num_mats, sizeof(uint32_t));
        if (!counts || !offsets)
        {
            if (counts) RwFree(counts);
            if (offsets) RwFree(offsets);
            return;
        }

        uint32_t total_idx = 0;
        for (RwInt32 ti = 0; ti < num_tris; ++ti)
        {
            const RpTriangle& t = tris[ti];
            if (t.vertIndex[0] >= num_verts || t.vertIndex[1] >= num_verts || t.vertIndex[2] >= num_verts) continue;
            uint32_t mi = (num_mats > 1) ? (uint32_t)t.matIndex : 0u;
            if (mi >= num_mats) continue;
            counts[mi] += 3u;
            total_idx += 3u;
        }

        if (total_idx > 0)
        {
            uint16_t* indices = (uint16_t*)RwMalloc((size_t)total_idx * sizeof(uint16_t));
            if (indices)
            {
                uint32_t cursor = 0;
                for (uint32_t mi = 0; mi < num_mats; ++mi)
                {
                    offsets[mi] = cursor;
                    cursor += counts[mi];
                    counts[mi] = 0;
                }
                for (RwInt32 ti = 0; ti < num_tris; ++ti)
                {
                    const RpTriangle& t = tris[ti];
                    if (t.vertIndex[0] >= num_verts || t.vertIndex[1] >= num_verts || t.vertIndex[2] >= num_verts) continue;
                    uint32_t mi = (num_mats > 1) ? (uint32_t)t.matIndex : 0u;
                    if (mi >= num_mats) continue;
                    uint32_t pos = offsets[mi] + counts[mi];
                    indices[pos + 0] = (uint16_t)t.vertIndex[0];
                    indices[pos + 1] = (uint16_t)t.vertIndex[1];
                    indices[pos + 2] = (uint16_t)t.vertIndex[2];
                    counts[mi] += 3u;
                }
                sceKernelDcacheWritebackRange(indices, (size_t)total_idx * sizeof(uint16_t));
                gw->skin_mat_indices = indices;
                gw->skin_mat_offsets = offsets;
                gw->skin_mat_counts = counts;
                gw->skin_mat_num = num_mats;

                // Preconvert inverse bind matrices to 16-byte aligned ScePspFMatrix4 for fast VFPU loads.
                RpSkin* skin = gw->skin;
                if (skin && skin->numBones > 0 && skin->numBones <= 64 && skin->skinToBoneMatrices)
                {
                    ScePspFMatrix4* inv_psp = (ScePspFMatrix4*)RwMalloc((size_t)skin->numBones * sizeof(ScePspFMatrix4));
                    if (inv_psp)
                    {
                        for (RwUInt32 b = 0; b < skin->numBones; ++b)
                        {
                            rwmat_to_psp(&skin->skinToBoneMatrices[b], &inv_psp[b]);
                        }
                        gw->skin_inv_binds_psp = inv_psp;
                    }
                }

                // Cluster opaque material triangles into <=8-bone palettes before building GE batches
                // (reduces GE draw calls and sceGuBoneMatrix uploads by 50-80% with zero visual loss).
                if (s_skin_submit_optimized && !gw->skin_morph_dynamic && skin &&
                    skin->numBones > 8 && skin->numBones <= 64 &&
                    skin->vertexBoneIndices && skin->vertexBoneWeights && total_idx >= 9)
                {
                    uint32_t max_mat_idx = 0;
                    for (uint32_t mi = 0; mi < num_mats; ++mi)
                        if (counts[mi] > max_mat_idx) max_mat_idx = counts[mi];
                    if (max_mat_idx >= 9)
                    {
                        uint64_t* vmasks = (uint64_t*)RwMalloc((size_t)num_verts * sizeof(uint64_t));
                        uint16_t* tmp_idx = (uint16_t*)RwMalloc((size_t)max_mat_idx * sizeof(uint16_t));
                        uint8_t* tmp_grp = (uint8_t*)RwMalloc((size_t)(max_mat_idx / 3u));
                        if (vmasks && tmp_idx && tmp_grp)
                        {
                            for (RwUInt32 v = 0; v < num_verts; ++v)
                                vmasks[v] = psp_skin_vertex_mask(skin->numBones, skin->vertexBoneIndices[v],
                                                                 (const float*)&skin->vertexBoneWeights[v]);
                            uint64_t prev_mask = 0ULL;
                            bool reordered_any = false;
                            for (uint32_t mi = 0; mi < num_mats; ++mi)
                            {
                                if (counts[mi] < 9) continue;
                                RpMaterial* mat = (geom->matList.materials && mi < (uint32_t)geom->matList.numMaterials)
                                                      ? geom->matList.materials[mi]
                                                      : NULL;
                                const bool translucent = mat && (mat->color.alpha < 255);
                                if (translucent) continue;
                                if (psp_skin_cluster_material(indices + offsets[mi], counts[mi],
                                                              vmasks, (unsigned)num_verts,
                                                              tmp_idx, tmp_grp, &prev_mask))
                                {
                                    memcpy(indices + offsets[mi], tmp_idx, (size_t)counts[mi] * sizeof(uint16_t));
                                    reordered_any = true;
                                }
                            }
                            if (reordered_any)
                                sceKernelDcacheWritebackRange(indices, (size_t)total_idx * sizeof(uint16_t));
                        }
                        if (tmp_grp) RwFree(tmp_grp);
                        if (tmp_idx) RwFree(tmp_idx);
                        if (vmasks) RwFree(vmasks);
                    }
                }

                build_skin_hw_batches(gw, indices, offsets, counts, num_mats, total_idx);
                if (gw->skin_hw_batch_count > 0 && gw->skin_hw_batches)
                {
                    uint64_t umask = 0;
                    for (uint32_t bi = 0; bi < gw->skin_hw_batch_count; ++bi)
                    {
                        const PspSkinHwBatch& batch = gw->skin_hw_batches[bi];
                        for (uint32_t k = 0; k < batch.bone_count; ++k)
                        {
                            if (batch.bones[k] < 64) umask |= ((uint64_t)1u << batch.bones[k]);
                        }
                    }
                    gw->skin_hw_used_mask = umask;
                }
                ensure_skin_bone_bounds(gw);
                build_skin_split_cache(gw);

                // Pack vertices into a bone-sorted single-stream layout (rigid 1-bone verts grouped by
                // bone index, followed by 2..4-bone blended verts) and remap skin_mat_indices so CPU VFPU
                // skinning loads each bone matrix at most once with 0 branches per rigid vertex and 1
                // sequential cache stream instead of 6 scattered arrays.
                uint16_t* old_to_new = NULL;
                if (!gw->skin_morph_dynamic && skin && skin->numBones >= 1 && skin->numBones <= 64 &&
                    geom->morphTarget && geom->morphTarget[0].verts &&
                    skin->vertexBoneIndices && skin->vertexBoneWeights &&
                    gw->skin_baked_colors)
                {
                    const uint32_t nb = (uint32_t)skin->numBones;
                    const RwV3d* src_pos = geom->morphTarget[0].verts;
                    const RwTexCoords* src_uv = geom->texCoords[0];
                    const uint32_t* baked_col = gw->skin_baked_colors;
                    const RwUInt32* b_indices = skin->vertexBoneIndices;
                    const RwMatrixWeights* b_weights = skin->vertexBoneWeights;

                    uint16_t bone_counts[64];
                    memset(bone_counts, 0, sizeof(bone_counts));
                    uint32_t rigid_count = 0;
                    uint32_t blend_count = 0;

                    for (RwUInt32 vi = 0; vi < num_verts; ++vi)
                    {
                        const RwMatrixWeights& bw = b_weights[vi];
                        if (bw.w1 <= 0.0001f && bw.w2 <= 0.0001f && bw.w3 <= 0.0001f)
                        {
                            uint32_t bi = b_indices[vi] & 0xFFu;
                            if (bi >= nb) bi = 0;
                            bone_counts[bi]++;
                            rigid_count++;
                        }
                        else
                        {
                            blend_count++;
                        }
                    }

                    uint16_t* bone_starts = (uint16_t*)RwMalloc((size_t)(nb + 1u) * sizeof(uint16_t));
                    PspSkinRigidVert* rigid_buf = (rigid_count > 0)
                        ? (PspSkinRigidVert*)RwMalloc((size_t)rigid_count * sizeof(PspSkinRigidVert)) : NULL;
                    PspSkinBlendVert* blend_buf = (blend_count > 0)
                        ? (PspSkinBlendVert*)RwMalloc((size_t)blend_count * sizeof(PspSkinBlendVert)) : NULL;
                    old_to_new = (uint16_t*)RwMalloc((size_t)num_verts * sizeof(uint16_t));

                    if (bone_starts && old_to_new &&
                        (rigid_count == 0 || rigid_buf != NULL) &&
                        (blend_count == 0 || blend_buf != NULL))
                    {
                        uint16_t bone_cursor[64];
                        uint32_t cur = 0;
                        for (uint32_t b = 0; b < nb; ++b)
                        {
                            bone_starts[b] = (uint16_t)cur;
                            bone_cursor[b] = (uint16_t)cur;
                            cur += bone_counts[b];
                        }
                        bone_starts[nb] = (uint16_t)cur;
                        uint32_t blend_cur = 0;

                        for (RwUInt32 vi = 0; vi < num_verts; ++vi)
                        {
                            const RwMatrixWeights& bw = b_weights[vi];
                            const RwV3d& p = src_pos[vi];
                            const float u = src_uv ? src_uv[vi].u : 0.0f;
                            const float v = src_uv ? src_uv[vi].v : 0.0f;
                            const uint32_t col = baked_col[vi];

                            if (bw.w1 <= 0.0001f && bw.w2 <= 0.0001f && bw.w3 <= 0.0001f)
                            {
                                uint32_t bi = b_indices[vi] & 0xFFu;
                                if (bi >= nb) bi = 0;
                                uint16_t ni = bone_cursor[bi]++;
                                old_to_new[vi] = ni;
                                PspSkinRigidVert& rv = rigid_buf[ni];
                                rv.x = p.x; rv.y = p.y; rv.z = p.z; rv.w = 1.0f;
                                rv.u = u; rv.v = v; rv.color = col; rv.pad = 0u;
                            }
                            else
                            {
                                uint16_t ni = (uint16_t)(rigid_count + blend_cur);
                                old_to_new[vi] = ni;
                                PspSkinBlendVert& bv = blend_buf[blend_cur++];
                                bv.x = p.x; bv.y = p.y; bv.z = p.z; bv.w = 1.0f;
                                bv.u = u; bv.v = v; bv.color = col;
                                bv.bone_packed = b_indices[vi];
                                bv.w0 = bw.w0; bv.w1 = bw.w1; bv.w2 = bw.w2; bv.w3 = bw.w3;
                            }
                        }

                        for (uint32_t k = 0; k < total_idx; ++k)
                        {
                            indices[k] = old_to_new[indices[k]];
                        }
                        sceKernelDcacheWritebackRange(indices, (size_t)total_idx * sizeof(uint16_t));

                        gw->skin_bone_starts = bone_starts;
                        gw->skin_rigid_verts = rigid_buf;
                        gw->skin_blend_verts = blend_buf;
                        gw->skin_rigid_count = rigid_count;
                        gw->skin_blend_count = blend_count;
                    }
                    else
                    {
                        if (bone_starts) RwFree(bone_starts);
                        if (rigid_buf) RwFree(rigid_buf);
                        if (blend_buf) RwFree(blend_buf);
                        if (old_to_new) { RwFree(old_to_new); old_to_new = NULL; }
                    }
                }

                // Compact the actually used bones into GE's eight slots. Small character
                // parts often reference only 1..8 bones of a much larger hierarchy.
                uint8_t hw_palette[8];
                unsigned hw_count = 0;
                if (skin && skin->vertexBoneIndices && skin->vertexBoneWeights)
                    hw_count = psp_skin_build_palette(hw_palette, skin->numBones, num_verts,
                        skin->vertexBoneIndices, (const float*)skin->vertexBoneWeights);
                if (!gw->skin_morph_dynamic && hw_count &&
                    geom->morphTarget && geom->morphTarget[0].verts &&
                    skin->vertexBoneIndices && skin->vertexBoneWeights &&
                    gw->skin_baked_colors)
                {
                    const uint32_t nb = hw_count;
                    const bool use_w8 = s_skin_submit_optimized && s_skin_w8_enabled;
                    const uint32_t w_bytes = use_w8 ? psp_skin_w8_tail_off(nb)
                                                    : (nb * (uint32_t)sizeof(float));
                    const size_t stride = (size_t)w_bytes + 24u;
                    uint8_t* hw_buf = (uint8_t*)RwMalloc((size_t)num_verts * stride);
                    if (hw_buf)
                    {
                        const RwV3d* src_pos = geom->morphTarget[0].verts;
                        const RwTexCoords* src_uv = geom->texCoords[0];
                        const uint32_t* baked_col = gw->skin_baked_colors;
                        const RwUInt32* b_indices = skin->vertexBoneIndices;
                        const RwMatrixWeights* b_weights = skin->vertexBoneWeights;

                        for (RwUInt32 vi = 0; vi < num_verts; ++vi)
                        {
                            const uint32_t dst_vi = old_to_new ? (uint32_t)old_to_new[vi] : (uint32_t)vi;
                            uint8_t* vp = hw_buf + (size_t)dst_vi * stride;
                            uint32_t packed = b_indices[vi];
                            const RwMatrixWeights& bw = b_weights[vi];
                            const float w4[4] = { bw.w0, bw.w1, bw.w2, bw.w3 };
                            const float u = src_uv ? src_uv[vi].u : 0.0f;
                            const float v = src_uv ? src_uv[vi].v : 0.0f;
                            float wf[8];
                            psp_skin_palette_weights(wf, nb, hw_palette, skin->numBones, packed, w4);
                            if (use_w8)
                            {
                                memset(vp, 0, w_bytes);
                                psp_skin_quantize_weights_u8(wf, nb, vp);
                            }
                            else
                            {
                                memcpy(vp, wf, (size_t)nb * sizeof(float));
                            }
                            BfVertex* tail = (BfVertex*)(vp + w_bytes);
                            tail->u = u;
                            tail->v = v;
                            tail->color = baked_col[vi];
                            tail->x = src_pos[vi].x;
                            tail->y = src_pos[vi].y;
                            tail->z = src_pos[vi].z;
                        }
                        sceKernelDcacheWritebackRange(hw_buf, (size_t)num_verts * stride);
                        gw->skin_hw_verts = hw_buf;
                        gw->skin_hw_bones = (uint8_t)nb;
                        gw->skin_hw_compact = use_w8 ? 2u : 0u;
                        memcpy(gw->skin_hw_bone_map, hw_palette, nb);
                        uint64_t umask = 0;
                        for (uint32_t k = 0; k < nb; ++k)
                        {
                            if (hw_palette[k] < 64) umask |= ((uint64_t)1u << hw_palette[k]);
                        }
                        gw->skin_hw_used_mask = umask;
                        ensure_skin_bone_bounds(gw);
                        build_skin_split_cache(gw);
                    }
                }
                if (old_to_new) RwFree(old_to_new);
                return;
            }
        }
        RwFree(counts);
        RwFree(offsets);
    }
}

__attribute__((optimize("Os")))
static void ensure_skin_mat_indices(PspGeometryWrap* gw)
{
    if (!gw || gw->skin_mat_indices) return;
    RpGeometry* geom = &gw->geom;
    if (!geom->triangles || geom->numTriangles <= 0 ||
        geom->matList.numMaterials <= 0 || !geom->matList.materials)
        return;
    const RwUInt32 num_verts = (RwUInt32)geom->numVertices;
    const uint32_t num_mats = (uint32_t)geom->matList.numMaterials;
    const RwInt32 num_tris = geom->numTriangles;
    const RpTriangle* tris = geom->triangles;

    uint32_t* counts = (uint32_t*)RwCalloc(num_mats, sizeof(uint32_t));
    uint32_t* offsets = (uint32_t*)RwCalloc(num_mats, sizeof(uint32_t));
    if (!counts || !offsets)
    {
        if (counts) RwFree(counts);
        if (offsets) RwFree(offsets);
        return;
    }
    uint32_t total_idx = 0;
    for (RwInt32 ti = 0; ti < num_tris; ++ti)
    {
        const RpTriangle& t = tris[ti];
        if (t.vertIndex[0] >= num_verts || t.vertIndex[1] >= num_verts || t.vertIndex[2] >= num_verts) continue;
        uint32_t mi = (num_mats > 1) ? (uint32_t)t.matIndex : 0u;
        if (mi >= num_mats) continue;
        counts[mi] += 3u;
        total_idx += 3u;
    }
    if (total_idx == 0)
    {
        RwFree(counts);
        RwFree(offsets);
        return;
    }
    uint16_t* indices = (uint16_t*)RwMalloc((size_t)total_idx * sizeof(uint16_t));
    if (!indices)
    {
        RwFree(counts);
        RwFree(offsets);
        return;
    }
    uint32_t cursor = 0;
    for (uint32_t mi = 0; mi < num_mats; ++mi)
    {
        offsets[mi] = cursor;
        cursor += counts[mi];
        counts[mi] = 0;
    }
    for (RwInt32 ti = 0; ti < num_tris; ++ti)
    {
        const RpTriangle& t = tris[ti];
        if (t.vertIndex[0] >= num_verts || t.vertIndex[1] >= num_verts || t.vertIndex[2] >= num_verts) continue;
        uint32_t mi = (num_mats > 1) ? (uint32_t)t.matIndex : 0u;
        if (mi >= num_mats) continue;
        uint32_t pos = offsets[mi] + counts[mi];
        indices[pos + 0] = (uint16_t)t.vertIndex[0];
        indices[pos + 1] = (uint16_t)t.vertIndex[1];
        indices[pos + 2] = (uint16_t)t.vertIndex[2];
        counts[mi] += 3u;
    }
    sceKernelDcacheWritebackRange(indices, (size_t)total_idx * sizeof(uint16_t));
    gw->skin_mat_indices = indices;
    gw->skin_mat_offsets = offsets;
    gw->skin_mat_counts = counts;
    gw->skin_mat_num = num_mats;
}

__attribute__((noinline, optimize("O2")))
static void render_skinned_atomic_cpu_fallback(
    PspGeometryWrap* gw, RpGeometry* geom, RpSkin* skin,
    const RwMatrix* model_ltm, const RwMatrix* hier_mats,
    const ScePspFMatrix4* s_bone_mats,
    RwUInt32 num_verts, RwUInt32 num_bones,
    bool has_idx_cache, int pre_cls, bool bake_model_ltm,
    bool can_direct_indexed, bool any_mod, const RwRGBA* uniform_mod_col,
    unsigned profile_flags, PspSkinProfileScope& profile,
    bool time_skin, uint64_t t_skin0);

__attribute__((noinline))
static void mul_bone_rw_rw(const RwMatrix& a, const RwMatrix& b, ScePspFMatrix4& dst)
{
    psp_mul_rw_rw_to_psp(a, b, dst);
}

__attribute__((noinline))
static void mul_bone_rw_psp(const RwMatrix& a, const ScePspFMatrix4& b, ScePspFMatrix4& dst)
{
    psp_mul_rw_psp_to_psp(a, b, dst);
}

__attribute__((noinline))
static PspBoneLruSlot* lookup_bone_lru_exact(const RwMatrix* hier_mats, const RwMatrix* inv_binds,
                                             RwUInt32 num_bones, uint64_t need_mask)
{
    if (!hier_mats || !inv_binds || num_bones == 0u || num_bones > PSP_BONE_LRU_MAX_BONES)
        return NULL;
    PspBoneLruSlot& slot = s_bone_lru[psp_bone_cache_slot_index(hier_mats)];
    const uint64_t matched = psp_bone_cache_match_mask(
        slot, hier_mats, inv_binds, num_bones, s_bone_wrap_count, need_mask);
    return (matched == need_mask) ? &slot : NULL;
}

__attribute__((noinline))
static void store_bone_lru_exact(const RwMatrix* hier_mats, const RwMatrix* inv_binds,
                                 RwUInt32 num_bones, uint64_t store_mask,
                                 const ScePspFMatrix4* computed_mats)
{
    if (!hier_mats || !inv_binds || !computed_mats ||
        num_bones == 0u || num_bones > PSP_BONE_LRU_MAX_BONES || store_mask == 0ULL)
        return;
    PspBoneLruSlot& slot = s_bone_lru[psp_bone_cache_slot_index(hier_mats)];
    psp_bone_cache_store_bones(slot, hier_mats, inv_binds, num_bones,
                               s_bone_wrap_count, alloc_bone_epoch(),
                               store_mask, computed_mats);
}

__attribute__((noinline, cold, optimize("Os")))
static void build_bones_local_slow_cold(const RwMatrix* hier_mats, const RwMatrix* inv_binds,
                                        const ScePspFMatrix4* inv_binds_psp, bool use_inv_psp,
                                        RwUInt32 num_bones, uint64_t missing_mask,
                                        ScePspFMatrix4* dst_mats)
{
    if (hier_mats && inv_binds)
    {
        for (RwUInt32 b = 0; b < num_bones; ++b)
        {
            if (!(missing_mask & ((uint64_t)1u << b))) continue;
            ScePspFMatrix4& dst_m = dst_mats[b];
            if (use_inv_psp)
                psp_mul_rw_psp_to_psp(hier_mats[b], inv_binds_psp[b], dst_m);
            else
                psp_mul_rw_rw_to_psp(hier_mats[b], inv_binds[b], dst_m);
            if (__builtin_expect(!psp_ge_matrix4x3_is_finite_inline(&dst_m.x.x), 0))
            {
                ++s_bad_ge_matrices;
                dst_m = kIdentGeMat;
            }
            bump_bone_mat_epoch(b);
        }
        return;
    }
    for (RwUInt32 b = 0; b < num_bones; ++b)
    {
        if (!(missing_mask & ((uint64_t)1u << b))) continue;
        psp_mat4_identity_scalar(dst_mats[b]);
        bump_bone_mat_epoch(b);
    }
}

static inline void check_bone_mat_finite_and_bump(uint32_t b, ScePspFMatrix4* dst_mats)
{
    const uint32_t* w = (const uint32_t*)&dst_mats[b].x.x;
    const uint32_t kExpMask = 0x7F800000u;
    const uint32_t kExpLimit = 151u << 23; // 0x4B800000u (|x| >= 2^24 or Inf/NaN)
    uint32_t bad = 0u;
    bad |= ((w[0]  & kExpMask) >= kExpLimit);
    bad |= ((w[1]  & kExpMask) >= kExpLimit);
    bad |= ((w[2]  & kExpMask) >= kExpLimit);
    bad |= ((w[4]  & kExpMask) >= kExpLimit);
    bad |= ((w[5]  & kExpMask) >= kExpLimit);
    bad |= ((w[6]  & kExpMask) >= kExpLimit);
    bad |= ((w[8]  & kExpMask) >= kExpLimit);
    bad |= ((w[9]  & kExpMask) >= kExpLimit);
    bad |= ((w[10] & kExpMask) >= kExpLimit);
    bad |= ((w[12] & kExpMask) >= kExpLimit);
    bad |= ((w[13] & kExpMask) >= kExpLimit);
    bad |= ((w[14] & kExpMask) >= kExpLimit);
    if (__builtin_expect(bad != 0u, 0))
    {
        ++s_bad_ge_matrices;
        dst_mats[b] = kIdentGeMat;
    }
    bump_bone_mat_epoch(b);
}

PSP_HOT_SKIN_SECTION __attribute__((noinline, optimize("O2")))
static void build_bones_local_batch(const RwMatrix* hier_mats, const RwMatrix* inv_binds,
                                    const ScePspFMatrix4* inv_binds_psp, bool use_inv_psp,
                                    RwUInt32 num_bones, uint64_t missing_mask,
                                    ScePspFMatrix4* dst_mats)
{
#if BFBB_HAS_PSP_VFPU
    if (__builtin_expect(
            hier_mats && inv_binds && use_inv_psp && g_psp_vfpu_enabled &&
            sizeof(RwMatrix) == 64u && sizeof(ScePspFMatrix4) == 64u &&
            psp_is_aligned16(hier_mats) && psp_is_aligned16(inv_binds_psp) && psp_is_aligned16(dst_mats), 1))
    {
        // Zero-stack two-phase loop: (1) pure 32-bit bit-walk + VFPU matmul (zero 64-bit shift,
        // zero stack array, zero sv.q -> lw stall per bone); (2) inline finite check + epoch bump.
        uint32_t lo0 = (uint32_t)missing_mask;
        if (num_bones < 32u) lo0 &= (1u << num_bones) - 1u;
        uint32_t hi0 = (num_bones > 32u) ? (uint32_t)(missing_mask >> 32) : 0u;
        if (num_bones > 32u && num_bones < 64u) hi0 &= (1u << (num_bones - 32u)) - 1u;
        uint32_t lo = lo0;
        while (lo)
        {
            const uint32_t b = (uint32_t)__builtin_ctz(lo);
            lo &= lo - 1u;
            psp_vfpu_mul_rw_psp_to_psp_raw(&hier_mats[b], &inv_binds_psp[b], &dst_mats[b]);
        }
        uint32_t hi = hi0;
        while (hi)
        {
            const uint32_t b = 32u + (uint32_t)__builtin_ctz(hi);
            hi &= hi - 1u;
            psp_vfpu_mul_rw_psp_to_psp_raw(&hier_mats[b], &inv_binds_psp[b], &dst_mats[b]);
        }
        while (lo0)
        {
            const uint32_t b = (uint32_t)__builtin_ctz(lo0);
            lo0 &= lo0 - 1u;
            check_bone_mat_finite_and_bump(b, dst_mats);
        }
        while (hi0)
        {
            const uint32_t b = 32u + (uint32_t)__builtin_ctz(hi0);
            hi0 &= hi0 - 1u;
            check_bone_mat_finite_and_bump(b, dst_mats);
        }
        return;
    }
#endif
    build_bones_local_slow_cold(hier_mats, inv_binds, inv_binds_psp, use_inv_psp,
                                num_bones, missing_mask, dst_mats);
}

__attribute__((noinline, cold, optimize("Os")))
static void record_skin_bone_profile_cold(uint64_t built_mask, uint64_t reused_mask)
{
    if (built_mask != 0ULL)
        s_cur_stats.skin_bones_built += (uint32_t)__builtin_popcountll(built_mask);
    if (reused_mask != 0ULL)
        s_cur_stats.skin_bones_reused += (uint32_t)__builtin_popcountll(reused_mask);
}

__attribute__((noinline, cold, optimize("Os")))
static void record_skin_q16_v4_profile_cold(const PspGeometryWrap* gw)
{
    for (unsigned i = 0u; i < gw->skin_hw_batch_count; ++i)
    {
        const PspSkinHwBatch& batch = gw->skin_hw_batches[i];
        const unsigned nb = batch.bone_count;
        const unsigned vstride = psp_skin_q16_stride(nb);
        s_cur_stats.skin_batch_refs += batch.count;
        s_cur_stats.skin_batch_vertices += batch.vertex_count;
        s_cur_stats.skin_batch_weights += batch.count * nb;
        s_cur_stats.skin_batch_bytes += batch.vertex_count * vstride + batch.count * 2u;
    }
}

__attribute__((noinline, cold, optimize("Os")))
static int skin_pre_cull_sphere_cold(const RpAtomic* atomic, const RwMatrix* model_ltm)
{
    RwSphere sph = atomic->boundingSphere;
    if (model_ltm)
    {
        RwV3d c = sph.center;
        sph.center.x = c.x * model_ltm->right.x + c.y * model_ltm->up.x + c.z * model_ltm->at.x + model_ltm->pos.x;
        sph.center.y = c.x * model_ltm->right.y + c.y * model_ltm->up.y + c.z * model_ltm->at.y + model_ltm->pos.y;
        sph.center.z = c.x * model_ltm->right.z + c.y * model_ltm->up.z + c.z * model_ltm->at.z + model_ltm->pos.z;
        float sx2 = model_ltm->right.x * model_ltm->right.x + model_ltm->right.y * model_ltm->right.y + model_ltm->right.z * model_ltm->right.z;
        float sy2 = model_ltm->up.x * model_ltm->up.x + model_ltm->up.y * model_ltm->up.y + model_ltm->up.z * model_ltm->up.z;
        float sz2 = model_ltm->at.x * model_ltm->at.x + model_ltm->at.y * model_ltm->at.y + model_ltm->at.z * model_ltm->at.z;
        float smax2 = sx2 > sy2 ? (sx2 > sz2 ? sx2 : sz2) : (sy2 > sz2 ? sy2 : sz2);
        if (smax2 > 0.0f && fabsf(smax2 - 1.0f) > 1e-3f) sph.radius *= sqrtf(smax2);
    }
    // Inflate radius to account for animated limbs extending past bind pose.
    sph.radius = sph.radius * 1.25f + 0.25f;
    RwFrustumTestResult fr = RwCameraFrustumTestSphere(s_active_cam, &sph);
    if (fr == rwSPHEREOUTSIDE) return -1;
    if (fr == rwSPHEREINSIDE) return 1;
    if (s_clip_planes_valid)
    {
        for (int pi = 0; pi < 6; ++pi)
        {
            if (pi == 1) continue; // PSP GE GU_CLIP_PLANES clips far Z in hardware
            const BfPlane& gp = s_guard_planes[pi];
            float d = gp.x * sph.center.x + gp.y * sph.center.y + gp.z * sph.center.z + gp.d;
            if (d < sph.radius) return 0;
        }
        return 1;
    }
    return 0;
}

// Returns -1 if animated local AABB is completely outside frustum,
//          1 if completely inside GE guardband (fast HW GE path),
//          0 if straddling guardband (or AABB unavailable).
__attribute__((noinline))
static int try_upgrade_skin_guard_box(PspGeometryWrap* gw, const RwMatrix* model_ltm,
                                      const RwMatrix* hier_mats, const RwMatrix* inv_binds,
                                      const ScePspFMatrix4* inv_binds_psp, bool use_inv_psp,
                                      ScePspFMatrix4* s_bone_mats, RwUInt32 num_bones,
                                      uint64_t hw_used_mask, bool profile_active)
{
    const bool same_cache = (s_bone_cache_frame == s_total_frames) &&
                            (s_bone_cache_hier == hier_mats) &&
                            (s_bone_cache_inv == inv_binds) &&
                            (s_bone_cache_count == num_bones) &&
                            (!s_bone_cache_baked) &&
                            (memcmp(&s_bone_cache_m0, &hier_mats[0], sizeof(RwMatrix)) == 0) &&
                            (num_bones <= 1 || memcmp(&s_bone_cache_m1, &hier_mats[1], sizeof(RwMatrix)) == 0);
    const uint64_t missing_mask = same_cache ? (hw_used_mask & ~s_bone_cache_mask) : hw_used_mask;
    if (missing_mask != 0)
    {
        const bool hier_skipped = s_anim_lod.active && s_anim_lod.was_hier_skipped(hier_mats);
        PspBoneLruSlot* lru_hit = hier_skipped
            ? lookup_bone_lru_exact(hier_mats, inv_binds, num_bones, hw_used_mask)
            : NULL;
        if (lru_hit)
        {
            if (__builtin_expect(profile_active, 0))
                record_skin_bone_profile_cold(0ULL, hw_used_mask);
            for (RwUInt32 b = 0; b < num_bones; ++b)
            {
                if (hw_used_mask & ((uint64_t)1u << b))
                {
                    s_bone_mats[b] = lru_hit->mats[b];
                    s_bone_mat_epoch[b] = lru_hit->epoch;
                }
            }
            s_bone_cache_frame = s_total_frames;
            s_bone_cache_hier = hier_mats;
            s_bone_cache_inv = inv_binds;
            s_bone_cache_count = num_bones;
            s_bone_cache_mask = hw_used_mask;
            s_bone_cache_baked = false;
            if (hier_mats && num_bones > 0)
            {
                s_bone_cache_m0 = hier_mats[0];
                if (num_bones > 1) s_bone_cache_m1 = hier_mats[1];
            }
        }
        else
        {
            if (__builtin_expect(profile_active, 0))
                record_skin_bone_profile_cold(missing_mask, hw_used_mask & ~missing_mask);
            build_bones_local_batch(hier_mats, inv_binds, inv_binds_psp, use_inv_psp,
                                    num_bones, missing_mask, s_bone_mats);
            if (same_cache)
            {
                s_bone_cache_mask |= missing_mask;
            }
            else
            {
                s_bone_cache_frame = s_total_frames;
                s_bone_cache_hier = hier_mats;
                s_bone_cache_inv = inv_binds;
                s_bone_cache_count = num_bones;
                s_bone_cache_mask = missing_mask;
                s_bone_cache_baked = false;
                if (hier_mats && num_bones > 0)
                {
                    s_bone_cache_m0 = hier_mats[0];
                    if (num_bones > 1) s_bone_cache_m1 = hier_mats[1];
                }
            }
            if (hier_skipped)
                store_bone_lru_exact(hier_mats, inv_binds, num_bones, missing_mask, s_bone_mats);
        }
    }
    else if (__builtin_expect(profile_active, 0))
    {
        record_skin_bone_profile_cold(0ULL, hw_used_mask);
    }
    float bcx, bcy, bcz, bex, bey, bez;
    if (!psp_skin_animated_local_aabb((const PspSkinBoneBox*)gw->skin_bone_bounds,
                                      s_bone_mats, num_bones, hw_used_mask,
                                      bcx, bcy, bcz, bex, bey, bez))
    {
        return 0;
    }
    if (model_ltm && !is_identity_rwmat(model_ltm))
    {
        PspFastPlane* const local_clip = (PspFastPlane*)psp_scratchpad()->local_clip;
        transform_planes_to_local(s_fast_clip_planes, model_ltm, local_clip);
        if (psp_skin_aabb_outside_frustum(local_clip, bcx, bcy, bcz, bex, bey, bez))
        {
            return -1;
        }
        PspFastPlane* const local_guard = (PspFastPlane*)psp_scratchpad()->local_guard;
        local_guard[0] = local_clip[0];
        for (int i = 2; i < 6; ++i)
        {
            const PspFastPlane& wp = s_fast_guard_planes[i];
            PspFastPlane& lp = local_guard[i];
            lp.x = wp.x * model_ltm->right.x + wp.y * model_ltm->right.y + wp.z * model_ltm->right.z;
            lp.y = wp.x * model_ltm->up.x    + wp.y * model_ltm->up.y    + wp.z * model_ltm->up.z;
            lp.z = wp.x * model_ltm->at.x    + wp.y * model_ltm->at.y    + wp.z * model_ltm->at.z;
            lp.d = wp.x * model_ltm->pos.x   + wp.y * model_ltm->pos.y   + wp.z * model_ltm->pos.z + wp.d;
            lp.ax = fabsf(lp.x);
            lp.ay = fabsf(lp.y);
            lp.az = fabsf(lp.z);
        }
        PspSimdPlane4& local_guard_s4 = *(PspSimdPlane4*)&psp_scratchpad()->simd_local_guard;
        psp_pack_simd_plane4(local_guard_s4, local_guard);
        return psp_skin_aabb_inside_guard_simd4(local_guard_s4, local_guard, bcx, bcy, bcz, bex, bey, bez) ? 1 : 0;
    }
    if (psp_skin_aabb_outside_frustum(s_fast_clip_planes, bcx, bcy, bcz, bex, bey, bez))
    {
        return -1;
    }
    return psp_skin_aabb_inside_guard_simd4(s_simd_guard_planes, s_fast_guard_planes, bcx, bcy, bcz, bex, bey, bez) ? 1 : 0;
}

__attribute__((noinline, cold, optimize("Os")))
static void build_skin_bones_baked_cold(const RwMatrix* model_ltm, const RwMatrix* hier_mats,
                                        const RwMatrix* inv_binds, const ScePspFMatrix4* inv_binds_psp,
                                        bool use_inv_psp, bool try_bone_guard_upgrade,
                                        RwUInt32 num_bones, uint64_t missing_mask,
                                        uint64_t hw_used_mask, ScePspFMatrix4* s_bone_mats)
{
    for (RwUInt32 b = 0; b < num_bones; ++b)
    {
        if (!(missing_mask & ((uint64_t)1u << b))) continue;
        ScePspFMatrix4& dst_m = s_bone_mats[b];
        if (hier_mats && inv_binds)
        {
            if (try_bone_guard_upgrade && (hw_used_mask & ((uint64_t)1u << b)))
            {
                ScePspFMatrix4 local_m __attribute__((aligned(16))) = dst_m;
                mul_bone_rw_psp(*model_ltm, local_m, dst_m);
            }
            else if (use_inv_psp)
            {
                ScePspFMatrix4 local_m __attribute__((aligned(16)));
                mul_bone_rw_psp(hier_mats[b], inv_binds_psp[b], local_m);
                mul_bone_rw_psp(*model_ltm, local_m, dst_m);
            }
            else
            {
                ScePspFMatrix4 local_m __attribute__((aligned(16)));
                mul_bone_rw_rw(hier_mats[b], inv_binds[b], local_m);
                mul_bone_rw_psp(*model_ltm, local_m, dst_m);
            }
        }
        else
        {
            psp_rwmat_to_psp_scalar(*model_ltm, dst_m);
        }
        bump_bone_mat_epoch(b);
    }
}

static void* skin_split_alloc(size_t bytes)
{
    return RwMalloc(bytes);
}

static void skin_split_free(void* ptr)
{
    RwFree(ptr);
}

__attribute__((noinline, cold, optimize("Os")))
static void build_skin_split_cache(PspGeometryWrap* gw)
{
    if (!gw || gw->skin_split_batches || !gw->skin_hw_batches || !gw->skin_hw_batch_verts ||
        gw->skin_hw_batch_count == 0u)
    {
        return;
    }
    PspSkinSplitBatch* sb = NULL;
    uint32_t sc = 0u;
    uint16_t* si = NULL;
    uint32_t total_idx = 0u;
    if (psp_skin_split_build(gw->skin_hw_batches, gw->skin_hw_batch_count,
                             (const uint8_t*)gw->skin_hw_batch_verts,
                             gw->skin_hw_compact == 2u,
                             skin_split_alloc, skin_split_free,
                             &sb, &sc, &si, &total_idx))
    {
        sceKernelDcacheWritebackRange(si, (size_t)total_idx * sizeof(uint16_t));
        gw->skin_split_batches = sb;
        gw->skin_split_indices = si;
        gw->skin_split_batch_count = sc;
    }
}

static uint16_t s_split_vstamp[SKIN_SCRATCH_VERTS];
static uint16_t s_split_vstamp_gen = 0u;

__attribute__((noinline, cold, optimize("Os")))
static bool render_skinned_atomic_mixed_split_batches(
    PspGeometryWrap* gw, RpGeometry* geom, const RwMatrix* model_ltm,
    const RwMatrix* hier_mats, const RwMatrix* inv_binds,
    const ScePspFMatrix4* s_bone_mats, RwUInt32 num_bones,
    unsigned profile_flags, PspSkinProfileScope& profile,
    bool time_skin, uint64_t t_skin0)
{
    const unsigned split_count = gw->skin_split_batch_count;
    if (!gw->skin_split_batches || !gw->skin_split_indices ||
        !gw->skin_hw_batches || !gw->skin_hw_batch_verts ||
        split_count < 1u || split_count > PSP_SKIN_SPLIT_MAX_BATCHES)
    {
        return false;
    }

    const uint8_t* const hw_vertices = (const uint8_t*)gw->skin_hw_batch_verts;
    const bool use_w8 = (gw->skin_hw_compact == 2u);
    const bool identity = (!model_ltm || is_identity_rwmat(model_ltm));

    PspFastPlane local_clip_buf[6];
    PspFastPlane local_guard_buf[6];
    const PspFastPlane* active_clip = s_fast_clip_planes;
    const PspFastPlane* active_guard = s_fast_guard_planes;
    ScePspFMatrix4 psp_model;
    if (!identity)
    {
        transform_planes_to_local(s_fast_clip_planes, model_ltm, local_clip_buf);
        transform_planes_to_local(s_fast_guard_planes, model_ltm, local_guard_buf);
        active_clip = local_clip_buf;
        active_guard = local_guard_buf;
        psp_rwmat_to_cam_rel(*model_ltm, s_cam_pos, psp_model);
    }

    uint8_t slice_state[PSP_SKIN_SPLIT_MAX_BATCHES];
    unsigned ge_slices = 0u, cpu_slices = 0u;
    float ge_min_z = 1e9f;
    const bool track_csn_z = __builtin_expect(s_csn_track_z, 0) && csn_should_track_z();
    for (unsigned i = 0u; i < split_count; ++i)
    {
        const PspSkinSplitBatch& sb = gw->skin_split_batches[i];
        const PspSkinHwBatch& batch = gw->skin_hw_batches[sb.parent_batch];
        if (sb.index_count < 3u || batch.bone_count == 0u)
        {
            slice_state[i] = 0u;
            continue;
        }
        float bcx, bcy, bcz, bex, bey, bez;
        unsigned gmask = 0x3Du;
        if (psp_skin_split_animated_aabb(sb, s_bone_mats, num_bones,
                                         bcx, bcy, bcz, bex, bey, bez))
        {
            if (psp_skin_aabb_outside_frustum(active_clip, bcx, bcy, bcz, bex, bey, bez))
            {
                slice_state[i] = 0u;
                continue;
            }
            gmask = psp_skin_aabb_guard_mask(active_guard, bcx, bcy, bcz, bex, bey, bez);
        }
        if (gmask == 0u)
        {
            if (track_csn_z)
            {
                csn_track_skin_ge_aabb(active_clip[0], bcx, bcy, bcz, bex, bey, bez, ge_min_z);
            }
            slice_state[i] = 1u;
            ++ge_slices;
        }
        else
        {
            if (batch.vertex_count > SKIN_SCRATCH_VERTS) return false;
            slice_state[i] = (uint8_t)(gmask | 0x80u);
            ++cpu_slices;
        }
    }

    if (ge_slices == 0u && cpu_slices == 0u)
    {
        profile.route(PSP_SKIN_GE, profile_flags);
        s_cur_stats.culled++;
        if (time_skin) s_cur_stats.skin_us += (uint32_t)(platform_time_us() - t_skin0);
        return true;
    }
    if (ge_min_z < 1e8f) csn_record_z(ge_min_z);

    const int base_vtype = (use_w8 ? GU_WEIGHT_8BIT : GU_WEIGHT_32BITF) |
        GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_3D | GU_INDEX_16BIT;
    const bool allow_reuse = true;
    bool model_set = false;
    int last_mat = -1;
    int last_ge_parent = -1;
    int last_cpu_parent = -1;
    ScePspFMatrix4 world_bones[8] __attribute__((aligned(16)));
    bool any_ge = false;
    bool any_cpu = false;

    // Two-pass submission: all GE slices first (preserving model, bone slots, and material
    // state), then all CPU-clipped slices grouped so world_bones and s_split_vstamp reuse
    // vertices shared across slices of the same parent batch.
    if (ge_slices > 0u)
    {
        for (unsigned i = 0u; i < split_count; ++i)
        {
            if (slice_state[i] != 1u) continue;
            const PspSkinSplitBatch& sb = gw->skin_split_batches[i];
            const PspSkinHwBatch& batch = gw->skin_hw_batches[sb.parent_batch];
            profile.next(PSP_SKIN_SUBMIT);
            if (!model_set)
            {
                if (!identity)
                {
                    safe_gu_set_model_matrix(&psp_model);
                    s_model_state = PSP_MODEL_CUSTOM;
                }
                else
                {
                    ensure_world_model();
                }
                model_set = true;
            }
            if ((int)sb.parent_batch != last_ge_parent)
            {
                for (unsigned b = 0u; b < batch.bone_count; ++b)
                {
                    upload_gu_bone_slot(b, batch.bones[b], hier_mats, inv_binds,
                                        allow_reuse, &s_bone_mats[batch.bones[b]]);
                }
                last_ge_parent = (int)sb.parent_batch;
            }
            if ((int)batch.material != last_mat)
            {
                RpMaterial* mat = geom->matList.materials[batch.material];
                RwTexture* tex = mat ? mat->texture : NULL;
                bind_psp_raster_fast(tex ? tex->raster : NULL, tex ? tex->filterAddressing : 0);
                set_hw_modulate(mat ? &mat->color : NULL);
                last_mat = (int)batch.material;
            }
            const int batch_vtype = base_vtype | GU_WEIGHTS(batch.bone_count);
            ensure_tex_uv_f32();
            sceGuDrawArray(GU_TRIANGLES, batch_vtype, (int)sb.index_count,
                           gw->skin_split_indices + sb.index_start,
                           hw_vertices + batch.vertex_offset);
            note_tex_draw();
            s_cur_stats.draws++;
            s_cur_stats.submitted_tris += sb.index_count / 3u;
            any_ge = true;
        }
    }

    if (cpu_slices > 0u)
    {
        for (unsigned i = 0u; i < split_count; ++i)
        {
            const uint8_t st = slice_state[i];
            if ((st & 0x80u) == 0u) continue;
            const PspSkinSplitBatch& sb = gw->skin_split_batches[i];
            const PspSkinHwBatch& batch = gw->skin_hw_batches[sb.parent_batch];
            const unsigned gmask = (unsigned)(st & 0x7Fu);

            profile.next(PSP_SKIN_VERTICES);
            const unsigned nb = batch.bone_count > 8u ? 8u : (unsigned)batch.bone_count;
            if ((int)sb.parent_batch != last_cpu_parent)
            {
                for (unsigned b = 0u; b < nb; ++b)
                {
                    const unsigned bidx = batch.bones[b];
                    if (!identity)
                        mul_bone_rw_psp(*model_ltm, s_bone_mats[bidx], world_bones[b]);
                    else
                        world_bones[b] = s_bone_mats[bidx];
                }
                if (++s_split_vstamp_gen == 0u)
                {
                    memset(s_split_vstamp, 0, sizeof(s_split_vstamp));
                    s_split_vstamp_gen = 1u;
                }
                last_cpu_parent = (int)sb.parent_batch;
            }
            const uint16_t gen = s_split_vstamp_gen;
            const unsigned w_bytes = use_w8 ? psp_skin_w8_tail_off(nb) : (nb * 4u);
            const unsigned stride = 24u + w_bytes;
            const uint8_t* const vbase = hw_vertices + batch.vertex_offset;
            const uint16_t* const sidx = gw->skin_split_indices + sb.index_start;
            const uint32_t icnt = sb.index_count;

            if ((int)batch.material != last_mat)
            {
                RpMaterial* mat = geom->matList.materials[batch.material];
                RwTexture* tex = mat ? mat->texture : NULL;
                bind_psp_raster_fast(tex ? tex->raster : NULL, tex ? tex->filterAddressing : 0);
                set_hw_modulate(mat ? &mat->color : NULL);
                last_mat = (int)batch.material;
            }

            BfVertex* const s_tri_tmp = s_world_tri_tmp;
            size_t batch_used = 0u;
            for (uint32_t k = 0u; k < icnt; ++k)
            {
                uint16_t vi = sidx[k];
                if (vi >= batch.vertex_count) vi = 0u;
                if (s_split_vstamp[vi] != gen)
                {
                    s_split_vstamp[vi] = gen;
                    const uint8_t* vsrc = vbase + (size_t)vi * stride;
                    const BfVertex* tail = (const BfVertex*)(vsrc + w_bytes);
                    BfVertex& dst = s_skin_buf[vi];
                    dst.u = tail->u;
                    dst.v = tail->v;
                    dst.color = tail->color;
                    const float px = tail->x, py = tail->y, pz = tail->z;
                    if (nb == 1u)
                    {
                        psp_skin_xform_point(world_bones[0], px, py, pz, dst.x, dst.y, dst.z);
                    }
                    else if (use_w8)
                    {
                        float ox = 0.0f, oy = 0.0f, oz = 0.0f;
                        for (unsigned b = 0u; b < nb; ++b)
                        {
                            const uint8_t wq = vsrc[b];
                            if (wq == 0u) continue;
                            if (wq == 128u)
                            {
                                psp_skin_xform_point(world_bones[b], px, py, pz, ox, oy, oz);
                                break;
                            }
                            const float wf = (float)wq * (1.0f / 128.0f);
                            float tx, ty, tz;
                            psp_skin_xform_point(world_bones[b], px, py, pz, tx, ty, tz);
                            ox += wf * tx; oy += wf * ty; oz += wf * tz;
                        }
                        dst.x = ox; dst.y = oy; dst.z = oz;
                    }
                    else
                    {
                        const float* wf_ptr = (const float*)vsrc;
                        float ox = 0.0f, oy = 0.0f, oz = 0.0f;
                        for (unsigned b = 0u; b < nb; ++b)
                        {
                            const float wf = wf_ptr[b];
                            if (wf <= 0.0f) continue;
                            float tx, ty, tz;
                            psp_skin_xform_point(world_bones[b], px, py, pz, tx, ty, tz);
                            ox += wf * tx; oy += wf * ty; oz += wf * tz;
                        }
                        dst.x = ox; dst.y = oy; dst.z = oz;
                    }
                }
                s_tri_tmp[batch_used++] = s_skin_buf[vi];
                if (batch_used >= 1536u)
                {
                    if (__builtin_expect(s_csn_track_z, 0))
                        csn_track_world_tris(s_tri_tmp, batch_used);
                    profile.next(PSP_SKIN_SUBMIT);
                    draw_world_triangles_clipped_masked(s_tri_tmp, batch_used, true, gmask);
                    batch_used = 0u;
                }
            }
            if (batch_used > 0u)
            {
                if (__builtin_expect(s_csn_track_z, 0))
                    csn_track_world_tris(s_tri_tmp, batch_used);
                profile.next(PSP_SKIN_SUBMIT);
                draw_world_triangles_clipped_masked(s_tri_tmp, batch_used, true, gmask);
            }
            any_cpu = true;
        }
        s_skin_cpu_vcache_frame = 0xFFFFFFFFu;
    }

    if (__builtin_expect(s_hw_mod_enabled, 0)) disable_hw_modulate();
    profile.route(any_cpu ? PSP_SKIN_CPU : PSP_SKIN_GE, profile_flags);
    s_cur_stats.skinned_draws++;
    if (!any_cpu && any_ge) s_cur_stats.hw_skinned_draws++;
    if (time_skin) s_cur_stats.skin_us += (uint32_t)(platform_time_us() - t_skin0);
    return true;
}

__attribute__((noinline, cold, optimize("Os")))
static bool render_skinned_atomic_mixed_batches(
    PspGeometryWrap* gw, RpGeometry* geom, const RwMatrix* model_ltm,
    const RwMatrix* hier_mats, const RwMatrix* inv_binds,
    const ScePspFMatrix4* s_bone_mats, RwUInt32 num_bones,
    unsigned profile_flags, PspSkinProfileScope& profile,
    bool time_skin, uint64_t t_skin0)
{
    const bool is_q16 = (gw->skin_hw_compact == 3u);
    const PspBakedSkinHeader* bh = is_q16 ? (const PspBakedSkinHeader*)gw->psp_baked_skin : NULL;
    const bool is_strip = is_q16 && (bh != NULL) && ((bh->reserved[0] & PSP_BAKED_SKIN_FLAG_STRIP) != 0u);
    if (!is_q16 && gw->skin_split_batches && gw->skin_split_indices && gw->skin_split_batch_count > 0u)
    {
        if (render_skinned_atomic_mixed_split_batches(
                gw, geom, model_ltm, hier_mats, inv_binds, s_bone_mats, num_bones,
                profile_flags, profile, time_skin, t_skin0))
        {
            return true;
        }
    }
    const unsigned batch_count = gw->skin_hw_batch_count;
    if (!gw->skin_hw_batches || !gw->skin_hw_batch_verts || !gw->skin_bone_bounds ||
        batch_count < 1u || batch_count > 64u)
        return false;
    const uint8_t* const hw_vertices = (const uint8_t*)gw->skin_hw_batch_verts;
    const PspSkinBoneBox* const bone_bounds = (const PspSkinBoneBox*)gw->skin_bone_bounds;
    const bool use_w8 = (gw->skin_hw_compact == 2u);
    const bool identity = (!model_ltm || is_identity_rwmat(model_ltm));

    PspFastPlane local_clip_buf[6];
    PspFastPlane local_guard_buf[6];
    const PspFastPlane* active_clip = s_fast_clip_planes;
    const PspFastPlane* active_guard = s_fast_guard_planes;
    ScePspFMatrix4 psp_model;
    if (!identity)
    {
        transform_planes_to_local(s_fast_clip_planes, model_ltm, local_clip_buf);
        transform_planes_to_local(s_fast_guard_planes, model_ltm, local_guard_buf);
        active_clip = local_clip_buf;
        active_guard = local_guard_buf;
        psp_rwmat_to_cam_rel(*model_ltm, s_cam_pos, psp_model);
    }

    // Pre-pass: classify all batches before issuing any draws.
    // 0 = culled/skip, 1 = HW-GE inside guardband, (gmask | 0x80) = CPU clip.
    uint8_t batch_state[64];
    unsigned ge_batches = 0u, cpu_batches = 0u, culled_batches = 0u;
    unsigned total_tris = 0u, cpu_tris = 0u;
    float ge_min_z = 1e9f;
    const bool track_csn_z = __builtin_expect(s_csn_track_z, 0) && csn_should_track_z();
    for (unsigned i = 0; i < batch_count; ++i)
    {
        const PspSkinHwBatch& batch = gw->skin_hw_batches[i];
        if (batch.count < 3u || batch.bone_count == 0u)
        {
            batch_state[i] = 0u;
            continue;
        }
        const unsigned tris = is_strip
            ? (batch.count >= 2u ? batch.count - 2u : 0u)
            : (batch.count / 3u);
        total_tris += tris;
        const uint64_t bmask = psp_skin_batch_bone_mask(batch.bones, batch.bone_count);
        float bcx, bcy, bcz, bex, bey, bez;
        unsigned gmask = 0x3Du;
        if (psp_skin_animated_local_aabb(bone_bounds, s_bone_mats, num_bones, bmask,
                                         bcx, bcy, bcz, bex, bey, bez))
        {
            if (psp_skin_aabb_outside_frustum(active_clip, bcx, bcy, bcz, bex, bey, bez))
            {
                batch_state[i] = 0u;
                ++culled_batches;
                continue;
            }
            gmask = psp_skin_aabb_guard_mask(active_guard, bcx, bcy, bcz, bex, bey, bez);
        }
        if (gmask == 0u)
        {
            if (track_csn_z)
            {
                csn_track_skin_ge_aabb(active_clip[0], bcx, bcy, bcz, bex, bey, bez, ge_min_z);
            }
            batch_state[i] = 1u;
            ++ge_batches;
        }
        else
        {
            // PSK1 v4 straddling batches fall back cleanly to live RpSkin CPU clip path.
            if (is_q16 || batch.vertex_count > SKIN_SCRATCH_VERTS) return false;
            batch_state[i] = (uint8_t)(gmask | 0x80u);
            ++cpu_batches;
            cpu_tris += tris;
        }
    }

    // If all batches were frustum-culled, we are done at zero GE/CPU cost.
    if (ge_batches == 0u && cpu_batches == 0u)
    {
        profile.route(PSP_SKIN_GE, profile_flags);
        s_cur_stats.culled++;
        if (time_skin) s_cur_stats.skin_us += (uint32_t)(platform_time_us() - t_skin0);
        return true;
    }

    // Only skip mixed path in favor of bone-sorted skin_rigid_verts when that
    // cache actually exists; PSK1 v3 baked skins have no skin_bone_starts, so
    // the compact pre-batched w8 path here avoids the slow 6-array ungrouped loop.
    if (!is_q16 && gw->skin_bone_starts != NULL &&
        ((ge_batches == 0u && culled_batches == 0u) || (cpu_tris * 2u > total_tris)))
    {
        return false;
    }
    if (ge_min_z < 1e8f) csn_record_z(ge_min_z);

    const int prim = is_strip ? GU_TRIANGLE_STRIP : GU_TRIANGLES;
    const uint8_t want_state = is_q16 ? 2u : 1u;
    const int base_vtype = is_q16
        ? (GU_WEIGHT_8BIT | GU_TEXTURE_16BIT | GU_COLOR_5551 | GU_VERTEX_16BIT | GU_TRANSFORM_3D | GU_INDEX_16BIT)
        : ((use_w8 ? GU_WEIGHT_8BIT : GU_WEIGHT_32BITF) |
           GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_3D | GU_INDEX_16BIT);
    const bool allow_reuse = true;
    bool model_set = false;
    int last_mat = -1;
    bool any_ge = false;
    bool any_cpu = false;

    for (unsigned i = 0; i < batch_count; ++i)
    {
        const uint8_t st = batch_state[i];
        if (st == 0u) continue;
        const PspSkinHwBatch& batch = gw->skin_hw_batches[i];
        const unsigned gmask = (st == 1u) ? 0u : (unsigned)(st & 0x7Fu);

        if (gmask == 0u)
        {
            profile.next(PSP_SKIN_SUBMIT);
            if (!model_set)
            {
                if (!identity)
                {
                    safe_gu_set_model_matrix(&psp_model);
                    s_model_state = PSP_MODEL_CUSTOM;
                }
                else
                {
                    ensure_world_model();
                }
                model_set = true;
            }
            for (unsigned b = 0; b < batch.bone_count; ++b)
            {
                upload_gu_bone_slot(b, batch.bones[b], hier_mats, inv_binds,
                                    allow_reuse, &s_bone_mats[batch.bones[b]], want_state);
            }
            if ((int)batch.material != last_mat)
            {
                RpMaterial* mat = geom->matList.materials[batch.material];
                RwTexture* tex = mat ? mat->texture : NULL;
                bind_psp_raster_fast(tex ? tex->raster : NULL, tex ? tex->filterAddressing : 0);
                set_hw_modulate(mat ? &mat->color : NULL);
                last_mat = (int)batch.material;
            }
            const int batch_vtype = base_vtype | GU_WEIGHTS(batch.bone_count);
            if (is_q16) set_gu_tex_q16(true);
            else ensure_tex_uv_f32();
            sceGuDrawArray(prim, batch_vtype, (int)batch.count,
                           (const uint16_t*)(hw_vertices + batch.index_offset),
                           hw_vertices + batch.vertex_offset);
            note_tex_draw();
            s_cur_stats.draws++;
            s_cur_stats.submitted_tris += is_strip
                ? (batch.count >= 2u ? batch.count - 2u : 0u)
                : (batch.count / 3u);
            any_ge = true;
        }
        else
        {
            profile.next(PSP_SKIN_VERTICES);
            // Pre-bake world bone matrices for just this batch's <=8 bones.
            ScePspFMatrix4 world_bones[8] __attribute__((aligned(16)));
            const unsigned nb = batch.bone_count > 8u ? 8u : batch.bone_count;
            for (unsigned b = 0; b < nb; ++b)
            {
                const unsigned bidx = batch.bones[b];
                if (!identity)
                    mul_bone_rw_psp(*model_ltm, s_bone_mats[bidx], world_bones[b]);
                else
                    world_bones[b] = s_bone_mats[bidx];
            }
            const unsigned w_bytes = use_w8 ? psp_skin_w8_tail_off(nb) : (nb * 4u);
            const unsigned stride = 24u + w_bytes;
            const uint8_t* vsrc = hw_vertices + batch.vertex_offset;
            const unsigned vcount = batch.vertex_count;
            BfVertex* dst = s_skin_buf;
            if (nb == 1u)
            {
                const ScePspFMatrix4& m0 = world_bones[0];
                for (unsigned vi = 0; vi < vcount; ++vi, vsrc += stride, ++dst)
                {
                    const BfVertex* tail = (const BfVertex*)(vsrc + w_bytes);
                    dst->u = tail->u;
                    dst->v = tail->v;
                    dst->color = tail->color;
                    psp_skin_xform_point(m0, tail->x, tail->y, tail->z, dst->x, dst->y, dst->z);
                }
            }
            else if (use_w8)
            {
                for (unsigned vi = 0; vi < vcount; ++vi, vsrc += stride, ++dst)
                {
                    const BfVertex* tail = (const BfVertex*)(vsrc + w_bytes);
                    dst->u = tail->u;
                    dst->v = tail->v;
                    dst->color = tail->color;
                    const float px = tail->x, py = tail->y, pz = tail->z;
                    float ox = 0.0f, oy = 0.0f, oz = 0.0f;
                    for (unsigned b = 0; b < nb; ++b)
                    {
                        const uint8_t wq = vsrc[b];
                        if (wq == 0u) continue;
                        const ScePspFMatrix4& m = world_bones[b];
                        if (wq == 128u)
                        {
                            psp_skin_xform_point(m, px, py, pz, ox, oy, oz);
                            break;
                        }
                        const float wf = (float)wq * (1.0f / 128.0f);
                        float tx, ty, tz;
                        psp_skin_xform_point(m, px, py, pz, tx, ty, tz);
                        ox += wf * tx;
                        oy += wf * ty;
                        oz += wf * tz;
                    }
                    dst->x = ox;
                    dst->y = oy;
                    dst->z = oz;
                }
            }
            else
            {
                for (unsigned vi = 0; vi < vcount; ++vi, vsrc += stride, ++dst)
                {
                    const float* wf_ptr = (const float*)vsrc;
                    const BfVertex* tail = (const BfVertex*)(vsrc + w_bytes);
                    dst->u = tail->u;
                    dst->v = tail->v;
                    dst->color = tail->color;
                    const float px = tail->x, py = tail->y, pz = tail->z;
                    float ox = 0.0f, oy = 0.0f, oz = 0.0f;
                    for (unsigned b = 0; b < nb; ++b)
                    {
                        const float wf = wf_ptr[b];
                        if (wf <= 0.0f) continue;
                        float tx, ty, tz;
                        psp_skin_xform_point(world_bones[b], px, py, pz, tx, ty, tz);
                        ox += wf * tx;
                        oy += wf * ty;
                        oz += wf * tz;
                    }
                    dst->x = ox;
                    dst->y = oy;
                    dst->z = oz;
                }
            }
            s_skin_cpu_vcache_frame = 0xFFFFFFFFu;

            profile.next(PSP_SKIN_SUBMIT);
            RpMaterial* mat = geom->matList.materials[batch.material];
            RwTexture* tex = mat ? mat->texture : NULL;
            bind_psp_raster_fast(tex ? tex->raster : NULL, tex ? tex->filterAddressing : 0);
            set_hw_modulate(mat ? &mat->color : NULL);
            const uint16_t* bidx = (const uint16_t*)(hw_vertices + batch.index_offset);
            BfVertex* const s_tri_tmp = s_world_tri_tmp;
            size_t batch_used = 0;
            for (unsigned k = 0; k < batch.count; ++k)
            {
                s_tri_tmp[batch_used++] = s_skin_buf[bidx[k]];
                if (batch_used >= 1536)
                {
                    if (__builtin_expect(s_csn_track_z, 0))
                        csn_track_world_tris(s_tri_tmp, batch_used);
                    draw_world_triangles_clipped_masked(s_tri_tmp, batch_used, true, gmask);
                    batch_used = 0;
                }
            }
            if (batch_used > 0)
            {
                if (__builtin_expect(s_csn_track_z, 0))
                    csn_track_world_tris(s_tri_tmp, batch_used);
                draw_world_triangles_clipped_masked(s_tri_tmp, batch_used, true, gmask);
            }
            model_set = false;
            last_mat = -1;
            any_cpu = true;
        }
    }

    if (__builtin_expect(s_hw_mod_enabled, 0)) disable_hw_modulate();
    profile.route(any_cpu ? PSP_SKIN_CPU : PSP_SKIN_GE, profile_flags);
    s_cur_stats.skinned_draws++;
    if (!any_cpu && any_ge) s_cur_stats.hw_skinned_draws++;
    if (time_skin) s_cur_stats.skin_us += (uint32_t)(platform_time_us() - t_skin0);
    return true;
}

__attribute__((noinline, cold, optimize("Os")))
static void scan_skin_cpu_mod_colors(const PspGeometryWrap* gw, const RpGeometry* geom,
                                     bool& any_mod, bool& mixed_mod,
                                     RwRGBA& uniform_storage, const RwRGBA*& uniform_col)
{
    const RwRGBA white = {255, 255, 255, 255};
    for (uint32_t mi = 0; mi < gw->skin_mat_num; ++mi)
    {
        if (gw->skin_mat_counts[mi] < 3) continue;
        RpMaterial* mat = geom->matList.materials[mi];
        RwRGBA mc_tmp;
        const RwRGBA* mc = resolve_inst_mod_color(mat ? &mat->color : &white, mc_tmp);
        if (!mc) mc = &white;
        if (!uniform_col)
        {
            uniform_storage = *mc;
            uniform_col = &uniform_storage;
        }
        else if (memcmp(uniform_col, mc, sizeof(RwRGBA)) != 0)
        {
            mixed_mod = true;
        }
        if (mc->red != 255 || mc->green != 255 || mc->blue != 255 || mc->alpha != 255)
            any_mod = true;
    }
    if (mixed_mod) uniform_col = NULL;
}

__attribute__((noinline, cold, optimize("Os")))
static void csn_track_skin_bone_bounds(const PspGeometryWrap* gw, const RwMatrix* model_ltm,
                                       const ScePspFMatrix4* bone_mats, RwUInt32 num_bones)
{
    if (!csn_should_track_z() || !gw->skin_bone_bounds || !bone_mats || num_bones == 0 || !s_clip_planes_valid)
        return;
    const PspSkinBoneBox* const bone_bounds = (const PspSkinBoneBox*)gw->skin_bone_bounds;
    const bool identity = (!model_ltm || is_identity_rwmat(model_ltm));
    PspFastPlane local_clip_buf[6];
    const PspFastPlane* active_clip = s_fast_clip_planes;
    if (!identity)
    {
        transform_planes_to_local(s_fast_clip_planes, model_ltm, local_clip_buf);
        active_clip = local_clip_buf;
    }
    float best = s_csn_cur_min_z;
    if (gw->skin_hw_batches && gw->skin_hw_batch_count > 0u)
    {
        for (unsigned i = 0u; i < gw->skin_hw_batch_count; ++i)
        {
            const PspSkinHwBatch& batch = gw->skin_hw_batches[i];
            if (batch.count < 3u || batch.bone_count == 0u) continue;
            const uint64_t bmask = psp_skin_batch_bone_mask(batch.bones, batch.bone_count);
            float bcx, bcy, bcz, bex, bey, bez;
            if (psp_skin_animated_local_aabb(bone_bounds, bone_mats, num_bones, bmask,
                                             bcx, bcy, bcz, bex, bey, bez) &&
                !psp_skin_aabb_outside_frustum(active_clip, bcx, bcy, bcz, bex, bey, bez))
            {
                csn_track_skin_ge_aabb(active_clip[0], bcx, bcy, bcz, bex, bey, bez, best);
            }
        }
    }
    else
    {
        const uint64_t all_mask = (num_bones >= 64u) ? ~0ULL : (((uint64_t)1u << num_bones) - 1ULL);
        float bcx, bcy, bcz, bex, bey, bez;
        if (psp_skin_animated_local_aabb(bone_bounds, bone_mats, num_bones, all_mask,
                                         bcx, bcy, bcz, bex, bey, bez) &&
            !psp_skin_aabb_outside_frustum(active_clip, bcx, bcy, bcz, bex, bey, bez))
        {
            csn_track_skin_ge_aabb(active_clip[0], bcx, bcy, bcz, bex, bey, bez, best);
        }
    }
    if (best < s_csn_cur_min_z) csn_record_z(best);
}

PSP_HOT_SKIN_SECTION __attribute__((noinline, optimize("O2")))
static void render_skinned_atomic_q16_v4(
    PspGeometryWrap* gw, RpGeometry* geom,
    const RwMatrix* hier_mats, const RwMatrix* inv_binds,
    const ScePspFMatrix4* s_bone_mats, const void* hw_vertices,
    bool bake_model_ltm, bool profile_active,
    bool time_skin, uint64_t t_skin0)
{
    const PspBakedSkinHeader* bh = (const PspBakedSkinHeader*)gw->psp_baked_skin;
    const bool is_strip = (bh && (bh->reserved[0] & PSP_BAKED_SKIN_FLAG_STRIP) != 0u);
    const int prim = is_strip ? GU_TRIANGLE_STRIP : GU_TRIANGLES;
    const bool allow_reuse = s_skin_submit_optimized && !bake_model_ltm;
    const int base_vtype = GU_WEIGHT_8BIT | GU_TEXTURE_16BIT | GU_COLOR_5551 |
                           GU_VERTEX_16BIT | GU_INDEX_16BIT | GU_TRANSFORM_3D;
    const unsigned batch_count = gw->skin_hw_batch_count;
    const PspSkinHwBatch* const batches = gw->skin_hw_batches;
    const uint8_t* const vbase = (const uint8_t*)hw_vertices;
    int last_mat = -1;
    uint32_t total_count = 0u;
    set_gu_tex_q16(true);
    for (unsigned i = 0u; i < batch_count; ++i)
    {
        const PspSkinHwBatch& batch = batches[i];
        const unsigned nb = batch.bone_count;
        for (unsigned b = 0u; b < nb; ++b)
        {
            upload_gu_bone_slot(b, batch.bones[b], hier_mats, inv_binds,
                                allow_reuse, &s_bone_mats[batch.bones[b]], 2u);
        }
        if ((int)batch.material != last_mat)
        {
            RpMaterial* mat = geom->matList.materials[batch.material];
            RwTexture* tex = mat ? mat->texture : NULL;
            const RwRGBA* mcol = mat ? &mat->color : NULL;
            const bool white_mat = !mcol ||
                (mcol->red == 255 && mcol->green == 255 && mcol->blue == 255 && mcol->alpha == 255);
            const bool fast_mat_hit =
                tex && tex->raster != NULL &&
                s_tex_enabled && !s_rs_raster_dirty && s_bound_filter_valid &&
                tex->raster == s_bound_raster &&
                tex->filterAddressing == s_bound_filter_addr &&
                tex->raster->palette == s_bound_palette &&
                white_mat && !s_inst_mod.active && !s_hw_mod_enabled;
            if (!fast_mat_hit)
            {
                bind_psp_raster_fast(tex ? tex->raster : NULL, tex ? tex->filterAddressing : 0);
                set_hw_modulate(mcol);
            }
            last_mat = (int)batch.material;
        }
        const int batch_vtype = base_vtype | GU_WEIGHTS(nb);
        sceGuDrawArray(prim, batch_vtype, (int)batch.count,
                       (const uint16_t*)(vbase + batch.index_offset),
                       vbase + batch.vertex_offset);
        note_tex_draw();
        total_count += batch.count;
    }
    if (__builtin_expect(s_hw_mod_enabled, 0)) disable_hw_modulate();
    s_cur_stats.draws += batch_count;
    s_cur_stats.submitted_tris += is_strip
        ? (total_count >= 2u * batch_count ? total_count - 2u * batch_count : 0u)
        : (total_count / 3u);
    if (__builtin_expect(profile_active, 0))
    {
        record_skin_q16_v4_profile_cold(gw);
    }
    s_cur_stats.skinned_draws++;
    s_cur_stats.hw_skinned_draws++;
    if (time_skin) s_cur_stats.skin_us += (uint32_t)(platform_time_us() - t_skin0);
}

__attribute__((noinline))
static void render_skinned_atomic_f32_w8(
    PspGeometryWrap* gw, RpGeometry* geom,
    const RwMatrix* hier_mats, const RwMatrix* inv_binds,
    const ScePspFMatrix4* s_bone_mats, const void* hw_vertices,
    bool bake_model_ltm, bool profile_active,
    bool time_skin, uint64_t t_skin0)
{
    ensure_tex_uv_f32();
    int last_mat = -1;
    const bool allow_reuse = s_skin_submit_optimized && !bake_model_ltm;
    const bool use_w8 = (gw->skin_hw_compact == 2u);
    const int base_vtype = (use_w8 ? GU_WEIGHT_8BIT : GU_WEIGHT_32BITF) |
        GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_3D |
        (s_skin_submit_optimized ? GU_INDEX_16BIT : 0);
    for (unsigned i = 0; i < gw->skin_hw_batch_count; ++i)
    {
        const PspSkinHwBatch& batch = gw->skin_hw_batches[i];
        for (unsigned b = 0; b < batch.bone_count; ++b)
        {
            upload_gu_bone_slot(b, batch.bones[b], hier_mats, inv_binds,
                                allow_reuse, &s_bone_mats[batch.bones[b]]);
        }
        if ((int)batch.material != last_mat)
        {
            RpMaterial* mat = geom->matList.materials[batch.material];
            RwTexture* tex = mat ? mat->texture : NULL;
            bind_psp_raster_fast(tex ? tex->raster : NULL, tex ? tex->filterAddressing : 0);
            set_hw_modulate(mat ? &mat->color : NULL);
            last_mat = (int)batch.material;
        }
        const unsigned weights = s_skin_submit_optimized ? batch.bone_count : 8u;
        const int batch_vtype = base_vtype | GU_WEIGHTS(weights);
        sceGuDrawArray(GU_TRIANGLES, batch_vtype, (int)batch.count,
                       s_skin_submit_optimized ? (const uint16_t*)((const uint8_t*)hw_vertices + batch.index_offset) : NULL,
                       (const uint8_t*)hw_vertices + batch.vertex_offset);
        s_cur_stats.draws++;
        s_cur_stats.submitted_tris += batch.count / 3u;
        if (__builtin_expect(profile_active, 0))
        {
            const unsigned vstride = use_w8 ? psp_skin_w8_stride(weights) : (24u + weights * 4u);
            s_cur_stats.skin_batch_refs += batch.count;
            s_cur_stats.skin_batch_vertices += batch.vertex_count;
            s_cur_stats.skin_batch_weights += batch.count * weights;
            s_cur_stats.skin_batch_bytes += batch.vertex_count * vstride +
                (s_skin_submit_optimized ? batch.count * 2u : 0);
        }
    }
    if (__builtin_expect(s_hw_mod_enabled, 0)) disable_hw_modulate();
    s_cur_stats.skinned_draws++;
    s_cur_stats.hw_skinned_draws++;
    if (time_skin) s_cur_stats.skin_us += (uint32_t)(platform_time_us() - t_skin0);
}

__attribute__((noinline, cold, optimize("Os")))
static void render_skinned_atomic_single_hw_cold(
    PspGeometryWrap* gw, RpGeometry* geom,
    const RwMatrix* hier_mats, const RwMatrix* inv_binds,
    const ScePspFMatrix4* s_bone_mats, const void* hw_vertices,
    bool bake_model_ltm, bool time_skin, uint64_t t_skin0)
{
    const uint32_t nb = (uint32_t)gw->skin_hw_bones;
    const bool allow_reuse = s_skin_submit_optimized && !bake_model_ltm;
    ensure_tex_uv_f32();
    for (uint32_t b = 0; b < nb; ++b)
    {
        upload_gu_bone_slot(b, gw->skin_hw_bone_map[b], hier_mats, inv_binds,
                            allow_reuse, &s_bone_mats[gw->skin_hw_bone_map[b]]);
    }
    const int vtype = ((gw->skin_hw_compact == 2u) ? GU_WEIGHT_8BIT : GU_WEIGHT_32BITF) |
                      GU_WEIGHTS(nb) | GU_INDEX_16BIT |
                      GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_3D;
    for (uint32_t mi = 0; mi < gw->skin_mat_num; ++mi)
    {
        uint32_t cnt = gw->skin_mat_counts[mi];
        if (cnt < 3) continue;
        RpMaterial* mat = geom->matList.materials[mi];
        RwTexture* tex = mat ? mat->texture : NULL;
        bind_psp_raster_fast(tex ? tex->raster : NULL, tex ? tex->filterAddressing : 0);
        set_hw_modulate(mat ? &mat->color : NULL);
        sceGuDrawArray(GU_TRIANGLES, vtype, (int)cnt,
                       gw->skin_mat_indices + gw->skin_mat_offsets[mi], hw_vertices);
        note_tex_draw();
        s_cur_stats.draws++;
        s_cur_stats.submitted_tris += cnt / 3u;
    }
    if (__builtin_expect(s_hw_mod_enabled, 0)) disable_hw_modulate();
    s_cur_stats.skinned_draws++;
    s_cur_stats.hw_skinned_draws++;
    if (time_skin) s_cur_stats.skin_us += (uint32_t)(platform_time_us() - t_skin0);
}

__attribute__((noinline, cold, optimize("Os")))
static bool apply_skin_bone_lru_hit_cold(
    const RwMatrix* hier_mats, const RwMatrix* inv_binds,
    RwUInt32 num_bones, uint64_t need_mask, bool can_hw_ge_skin,
    ScePspFMatrix4*& s_bone_mats)
{
    PspBoneLruSlot* lru_slot = lookup_bone_lru_exact(hier_mats, inv_binds, num_bones, need_mask);
    if (!lru_slot) return false;
    if (can_hw_ge_skin)
    {
        // Zero-copy GE path: point directly at exact cached matrices with the slot's
        // unique generation epoch so s_gu_bone_slots reuses across batches & frames.
        s_bone_mats = lru_slot->mats;
        const uint32_t lep = lru_slot->epoch;
        for (RwUInt32 b = 0; b < num_bones; ++b)
        {
            if (need_mask & ((uint64_t)1u << b)) s_bone_mat_epoch[b] = lep;
        }
        s_bone_cache_frame = 0xFFFFFFFFu;
        s_bone_cache_mask = 0;
    }
    else
    {
        for (RwUInt32 b = 0; b < num_bones; ++b)
        {
            if (need_mask & ((uint64_t)1u << b))
            {
                s_bone_mats[b] = lru_slot->mats[b];
                s_bone_mat_epoch[b] = lru_slot->epoch;
            }
        }
        s_bone_cache_frame = s_total_frames;
        s_bone_cache_hier = hier_mats;
        s_bone_cache_inv = inv_binds;
        s_bone_cache_count = num_bones;
        s_bone_cache_mask = need_mask;
        s_bone_cache_baked = false;
        s_bone_cache_m0 = hier_mats[0];
        if (num_bones > 1) s_bone_cache_m1 = hier_mats[1];
    }
    return true;
}

__attribute__((noinline, cold, optimize("Os")))
static int try_skin_guard_upgrade_cold(
    PspGeometryWrap* gw, RpGeometry* geom, const RwMatrix* model_ltm,
    const RwMatrix* hier_mats, const RwMatrix* inv_binds,
    const ScePspFMatrix4* inv_binds_psp, bool use_inv_psp,
    ScePspFMatrix4* s_bone_mats, RwUInt32 num_bones,
    uint64_t hw_used_mask, bool has_hw_batch_cache,
    bool profile_active, PspSkinProfileScope& profile,
    bool time_skin, uint64_t t_skin0)
{
    profile.next(PSP_SKIN_BONES);
    const int guard_rc = try_upgrade_skin_guard_box(
        gw, model_ltm, hier_mats, inv_binds, inv_binds_psp,
        use_inv_psp, s_bone_mats, num_bones, hw_used_mask,
        profile_active);
    if (guard_rc < 0)
    {
        profile.route(PSP_SKIN_GE, 1u | (gw->skin_morph_dynamic ? 2u : 0u));
        s_cur_stats.culled++;
        if (time_skin) s_cur_stats.skin_us += (uint32_t)(platform_time_us() - t_skin0);
        return -1;
    }
    if (guard_rc > 0)
    {
        return 1;
    }
    if (has_hw_batch_cache && s_skin_submit_optimized && gw->skin_hw_batch_count >= 1u)
    {
        const unsigned mixed_flags = 1u | (gw->skin_morph_dynamic ? 2u : 0u);
        if (render_skinned_atomic_mixed_batches(
                gw, geom, model_ltm, hier_mats, inv_binds, s_bone_mats, num_bones,
                mixed_flags, profile, time_skin, t_skin0))
        {
            return -1;
        }
    }
    return 0;
}

__attribute__((noinline, cold, optimize("Os")))
static bool cutscene_skin_bones_outside_cold(const RpAtomic* atomic, const RwMatrix* model_ltm,
                                             const RwMatrix* hier_mats, RwUInt32 num_bones)
{
    if (!hier_mats || num_bones == 0u) return false;
    if (num_bones > 64u) num_bones = 64u;
    PspCsnVec3 bpos[64];
    if (model_ltm)
    {
        for (RwUInt32 b = 0; b < num_bones; ++b)
        {
            const RwV3d& p = hier_mats[b].pos;
            bpos[b].x = p.x * model_ltm->right.x + p.y * model_ltm->up.x + p.z * model_ltm->at.x + model_ltm->pos.x;
            bpos[b].y = p.x * model_ltm->right.y + p.y * model_ltm->up.y + p.z * model_ltm->at.y + model_ltm->pos.y;
            bpos[b].z = p.x * model_ltm->right.z + p.y * model_ltm->up.z + p.z * model_ltm->at.z + model_ltm->pos.z;
        }
    }
    else
    {
        for (RwUInt32 b = 0; b < num_bones; ++b)
        {
            bpos[b].x = hier_mats[b].pos.x;
            bpos[b].y = hier_mats[b].pos.y;
            bpos[b].z = hier_mats[b].pos.z;
        }
    }
    float r = (atomic && atomic->boundingSphere.radius > 0.0f) ? atomic->boundingSphere.radius : 2.0f;
    float pad = r * 1.5f + 0.5f;
    if (pad < 2.5f) pad = 2.5f;
    float px[6], py[6], pz[6], pd[6];
    for (int i = 0; i < 6; ++i)
    {
        px[i] = s_fast_clip_planes[i].x;
        py[i] = s_fast_clip_planes[i].y;
        pz[i] = s_fast_clip_planes[i].z;
        pd[i] = s_fast_clip_planes[i].d;
    }
    return psp_csn_bones_aabb_outside_planes(bpos, (int)num_bones, pad, px, py, pz, pd);
}

PSP_HOT_SKIN_SECTION __attribute__((noinline, optimize("O2")))
void render_skinned_atomic(RpAtomic* atomic, PspGeometryWrap* gw, const RwMatrix* model_ltm,
                           RpHAnimHierarchy* hier, int pre_sphere_cls)
{
    RpGeometry* geom = &gw->geom;
    RpSkin* skin = gw->skin;
    if (!skin || !geom->morphTarget || !geom->morphTarget[0].verts || !geom->mesh) return;

    RwUInt32 num_verts = (RwUInt32)geom->numVertices;
    if (num_verts == 0 || num_verts > SKIN_SCRATCH_VERTS) return;

    // Conservative coarse sphere test BEFORE bone matrix multiply & CPU vertex skinning.
    ScePspFMatrix4* s_bone_mats = (ScePspFMatrix4*)psp_scratchpad()->bone_mats;
    int pre_cls = 0; // 0=unknown/clip, 1=safely inside guardband
    const bool allow_bind_sphere = psp_csn_allow_skin_bind_sphere_cull(s_csn_active_frame);
    if (__builtin_expect(allow_bind_sphere, 1))
    {
        if (pre_sphere_cls >= 2)
        {
            pre_cls = 1;
        }
        else if (pre_sphere_cls >= 0 && atomic->worldBoundingSphere.radius > 0.0f)
        {
            // Caller (iModelCull / bucket cache) already proved the uninflated sphere is not OUTSIDE;
            // inflating the radius for animated limbs can never push it OUTSIDE, so test only the
            // 5 GE guardband planes directly in scratchpad (skipping redundant RwCameraFrustumTestSphere).
            if (s_clip_planes_valid)
            {
                const RwSphere& sph = atomic->worldBoundingSphere;
                const float rad = sph.radius * 1.25f + 0.25f;
                bool inside_guard = true;
                for (int pi = 0; pi < 6; ++pi)
                {
                    if (pi == 1) continue; // PSP GE GU_CLIP_PLANES clips far Z in hardware
                    const BfPlane& gp = s_guard_planes[pi];
                    float d = gp.x * sph.center.x + gp.y * sph.center.y + gp.z * sph.center.z + gp.d;
                    if (d < rad)
                    {
                        inside_guard = false;
                        break;
                    }
                }
                if (inside_guard) pre_cls = 1;
            }
        }
        else if (__builtin_expect(s_active_cam && atomic->boundingSphere.radius > 0.0f, 0))
        {
            const int sc = skin_pre_cull_sphere_cold(atomic, model_ltm);
            if (sc < 0)
            {
                s_cur_stats.culled++;
                return;
            }
            pre_cls = sc;
        }
    }

    const bool profile_active = s_render_profile && (s_total_frames % 30u == 0);
    const bool time_skin = s_perf_sample || profile_active;
    uint64_t t_skin0 = time_skin ? platform_time_us() : 0ULL;
    PspSkinProfileScope profile(profile_active
        ? &s_cur_stats.skin_profile : NULL, platform_time_us, t_skin0,
        &s_cur_stats.gpu_wait_us, num_verts);
    if (!gw->skin_cache_ready) build_skin_cache(gw);

    // Check if we can use the zero-copy indexed GU_INDEX_16BIT fast path directly into s_clip_buf.
    const bool has_idx_cache = (gw->skin_mat_indices != NULL && gw->skin_mat_num > 0 && geom->matList.materials != NULL);
    const bool has_hw_batch_cache = (gw->skin_hw_batch_verts != NULL && gw->skin_hw_batches != NULL &&
                                     gw->skin_hw_batch_count > 0 && geom->matList.materials != NULL);
    const bool has_hw_single_cache = (gw->skin_hw_verts != NULL && gw->skin_hw_bones >= 1 &&
                                      gw->skin_hw_bones <= 8 && has_idx_cache);
    const bool has_hw_ge_cache = has_hw_batch_cache || has_hw_single_cache;
    // Hardware GE skinning uses GU_LIGHTING + sceGuAmbient per material for zero-copy RGBA tint,
    // supporting both uniform and mixed material colors with 0 CPU vertex copies.
    bool can_hw_ge_skin = (pre_cls == 1) && has_hw_ge_cache;
    const RwMatrix* hier_mats = (hier && hier->pMatrixArray) ? hier->pMatrixArray : NULL;
    const RwMatrix* inv_binds = skin->skinToBoneMatrices;
    const ScePspFMatrix4* inv_binds_psp = (const ScePspFMatrix4*)gw->skin_inv_binds_psp;
    const bool use_inv_psp = (inv_binds_psp != NULL) && psp_is_aligned16(inv_binds_psp);
    const bool try_bone_guard_upgrade = (!can_hw_ge_skin) && has_hw_ge_cache &&
        (gw->skin_bone_bounds != NULL) && s_clip_planes_valid &&
        (hier_mats != NULL) && (inv_binds != NULL);

    RwUInt32 num_bones = skin->numBones;
    if (num_bones > 64) num_bones = 64;

    const uint64_t all_bones_mask = (num_bones >= 64) ? ~0ULL : (((uint64_t)1u << num_bones) - 1ULL);
    const uint64_t hw_used_mask = gw->skin_hw_used_mask
        ? (gw->skin_hw_used_mask & all_bones_mask) : all_bones_mask;

    // When coarse sphere straddled guardband (pre_cls == 0), test the exact conservative
    // animated bone AABB in local space before falling back to CPU skinning.
    if (__builtin_expect(try_bone_guard_upgrade, 0))
    {
        const int up_rc = try_skin_guard_upgrade_cold(
            gw, geom, model_ltm, hier_mats, inv_binds, inv_binds_psp,
            use_inv_psp, s_bone_mats, num_bones, hw_used_mask,
            has_hw_batch_cache, profile_active, profile, time_skin, t_skin0);
        if (up_rc < 0) return;
        if (up_rc > 0)
        {
            pre_cls = 1;
            can_hw_ge_skin = true;
        }
    }
    else if (__builtin_expect(s_csn_active_frame && !can_hw_ge_skin &&
                              s_clip_planes_valid && hier_mats != NULL && num_bones > 0u, 0))
    {
        if (cutscene_skin_bones_outside_cold(atomic, model_ltm, hier_mats, num_bones))
        {
            s_cur_stats.culled++;
            if (time_skin) s_cur_stats.skin_us += (uint32_t)(platform_time_us() - t_skin0);
            return;
        }
    }

    bool any_mod = false;
    RwRGBA uniform_mod_storage = {255, 255, 255, 255};
    const RwRGBA* uniform_mod_col = NULL;
    bool mixed_mod = false;
    if (__builtin_expect(!can_hw_ge_skin && has_idx_cache, 0))
    {
        scan_skin_cpu_mod_colors(gw, geom, any_mod, mixed_mod, uniform_mod_storage, uniform_mod_col);
    }

    const bool can_direct_indexed = (pre_cls == 1) && has_idx_cache && (!any_mod || uniform_mod_col != NULL) &&
                                    (num_verts <= CLIP_SCRATCH_VERTS);

    // Fallback reasons: guardband=1, dynamic morph=2, mixed colors=4, no GE cache=8.
    const unsigned profile_flags = (pre_cls != 1 ? 1u : 0u) |
        (gw->skin_morph_dynamic ? 2u : 0u) | (mixed_mod ? 4u : 0u) |
        (!has_hw_ge_cache ? 8u : 0u);
    profile.route(can_hw_ge_skin ? PSP_SKIN_GE : PSP_SKIN_CPU, profile_flags);
    profile.next(PSP_SKIN_BONES);

    // On the direct-indexed / hardware GE skin paths, keep vertices in model-local space and
    // apply model_ltm on the PSP GE (saves 1 matmul per bone!).
    const bool bake_model_ltm = (!can_direct_indexed && !can_hw_ge_skin) && (model_ltm != NULL);

    const uint64_t need_mask = can_hw_ge_skin ? hw_used_mask : all_bones_mask;

    const bool same_cache = (!bake_model_ltm) &&
                            (try_bone_guard_upgrade ||
                             ((s_bone_cache_frame == s_total_frames) &&
                              (hier_mats != NULL) &&
                              (s_bone_cache_hier == hier_mats) &&
                              (s_bone_cache_inv == inv_binds) &&
                              (s_bone_cache_count == num_bones) &&
                              (!s_bone_cache_baked) &&
                              (memcmp(&s_bone_cache_m0, &hier_mats[0], sizeof(RwMatrix)) == 0) &&
                              (num_bones <= 1 || memcmp(&s_bone_cache_m1, &hier_mats[1], sizeof(RwMatrix)) == 0)));
    uint64_t missing_mask = same_cache ? (need_mask & ~s_bone_cache_mask) : need_mask;
    const bool lru_eligible = (!bake_model_ltm && s_anim_lod.active &&
                               hier_mats != NULL && inv_binds != NULL &&
                               num_bones > 0 && num_bones <= PSP_BONE_LRU_MAX_BONES);
    const bool lru_skipped = lru_eligible && s_anim_lod.was_hier_skipped(hier_mats);
    const bool lru_store = lru_eligible && (lru_skipped || s_anim_lod.was_hier_throttled(hier_mats));
    if (__builtin_expect(missing_mask != 0 && lru_skipped, 0))
    {
        if (apply_skin_bone_lru_hit_cold(hier_mats, inv_binds, num_bones, need_mask,
                                         can_hw_ge_skin, s_bone_mats))
        {
            missing_mask = 0;
        }
    }
    if (__builtin_expect(profile_active && !try_bone_guard_upgrade, 0))
    {
        record_skin_bone_profile_cold(missing_mask, need_mask & ~missing_mask);
    }

    if (s_csn_track_z && (can_hw_ge_skin || can_direct_indexed))
    {
        csn_track_skinned_bones(hier_mats, model_ltm, num_bones);
    }

    if (missing_mask != 0)
    {
        if (__builtin_expect(bake_model_ltm, 0))
        {
            build_skin_bones_baked_cold(model_ltm, hier_mats, inv_binds, inv_binds_psp,
                                        use_inv_psp, try_bone_guard_upgrade,
                                        num_bones, missing_mask, hw_used_mask, s_bone_mats);
        }
        else
        {
            build_bones_local_batch(hier_mats, inv_binds, inv_binds_psp, use_inv_psp,
                                    num_bones, missing_mask, s_bone_mats);
        }
        if (bake_model_ltm)
        {
            s_bone_cache_frame = 0xFFFFFFFFu;
            s_bone_cache_mask = 0;
            s_bone_cache_baked = true;
        }
        else if (same_cache)
        {
            s_bone_cache_mask |= missing_mask;
        }
        else
        {
            s_bone_cache_frame = s_total_frames;
            s_bone_cache_hier = hier_mats;
            s_bone_cache_inv = inv_binds;
            s_bone_cache_count = num_bones;
            s_bone_cache_mask = missing_mask;
            s_bone_cache_baked = false;
            if (hier_mats && num_bones > 0)
            {
                s_bone_cache_m0 = hier_mats[0];
                if (num_bones > 1) s_bone_cache_m1 = hier_mats[1];
            }
        }
        if (lru_store && !bake_model_ltm)
        {
            store_bone_lru_exact(hier_mats, inv_binds, num_bones, missing_mask, s_bone_mats);
        }
    }

    // Hardware PSP GE skinning with compact palettes / eight-bone groups.
    // Material RGBA color modulation is applied directly on the GE via GU_LIGHTING + sceGuAmbient,
    // eliminating per-draw CPU vertex copies, modulation loops, and D-cache writebacks.
    if (can_hw_ge_skin)
    {
        if (__builtin_expect(s_csn_track_z, 0))
            csn_track_skin_bone_bounds(gw, model_ltm, s_bone_mats, num_bones);
        profile.next(PSP_SKIN_TINT);
        void* hw_vertices = gw->skin_hw_batch_count ? gw->skin_hw_batch_verts : gw->skin_hw_verts;

        profile.next(PSP_SKIN_SUBMIT);
        if (model_ltm && !is_identity_rwmat(model_ltm))
        {
            ScePspFMatrix4 psp_model;
            psp_rwmat_to_cam_rel(*model_ltm, s_cam_pos, psp_model);
            safe_gu_set_model_matrix(&psp_model);
            s_model_state = PSP_MODEL_CUSTOM;
        }
        else
        {
            ensure_world_model();
        }
        if (__builtin_expect(gw->skin_hw_batch_count != 0u, 1))
        {
            if (__builtin_expect(gw->skin_hw_compact == 3u, 1))
            {
                render_skinned_atomic_q16_v4(gw, geom, hier_mats, inv_binds,
                                             s_bone_mats, hw_vertices, bake_model_ltm,
                                             profile_active, time_skin, t_skin0);
                return;
            }
            render_skinned_atomic_f32_w8(gw, geom, hier_mats, inv_binds,
                                         s_bone_mats, hw_vertices, bake_model_ltm,
                                         profile_active, time_skin, t_skin0);
            return;
        }
        render_skinned_atomic_single_hw_cold(gw, geom, hier_mats, inv_binds,
                                             s_bone_mats, hw_vertices, bake_model_ltm,
                                             time_skin, t_skin0);
        return;
    }

    render_skinned_atomic_cpu_fallback(
        gw, geom, skin, model_ltm, hier_mats, s_bone_mats,
        num_verts, num_bones, has_idx_cache, pre_cls, bake_model_ltm,
        can_direct_indexed, any_mod, uniform_mod_col,
        profile_flags, profile, time_skin, t_skin0);
}

__attribute__((noinline, optimize("O2")))
static void render_skinned_atomic_cpu_fallback(
    PspGeometryWrap* gw, RpGeometry* geom, RpSkin* skin,
    const RwMatrix* model_ltm, const RwMatrix* hier_mats,
    const ScePspFMatrix4* s_bone_mats,
    RwUInt32 num_verts, RwUInt32 num_bones,
    bool has_idx_cache, int pre_cls, bool bake_model_ltm,
    bool can_direct_indexed, bool any_mod, const RwRGBA* uniform_mod_col,
    unsigned profile_flags, PspSkinProfileScope& profile,
    bool time_skin, uint64_t t_skin0)
{
    // Lazy CPU index table only when a baked-skin model straddles the guardband/near plane.
    ensure_tex_uv_f32();
    if (!gw->skin_mat_indices)
        ensure_skin_mat_indices(gw);
    if (!has_idx_cache)
        has_idx_cache = (gw->skin_mat_indices != NULL && gw->skin_mat_num > 0 && geom->matList.materials != NULL);

    const bool apply_uniform_mod = can_direct_indexed && any_mod && uniform_mod_col != NULL;
    const uint32_t mod_key = apply_uniform_mod
        ? ((uint32_t)uniform_mod_col->red | ((uint32_t)uniform_mod_col->green << 8) |
           ((uint32_t)uniform_mod_col->blue << 16) | ((uint32_t)uniform_mod_col->alpha << 24))
        : 0xFFFFFFFFu;

    // Double-pass alpha models (e.g. Bubble Buddy front+back 0x30) draw the exact same skinned
    // mesh twice in a row with identical hierarchy & color; reuse the already-skinned s_clip_buf
    // range at 0 CPU vertex cost!
    const bool hier_matches_vcache = (hier_mats != NULL) &&
                                     (s_skin_vcache_hier == hier_mats) &&
                                     (memcmp(&s_skin_vcache_m0, &hier_mats[0], sizeof(RwMatrix)) == 0) &&
                                     (num_bones <= 1 || memcmp(&s_skin_vcache_m1, &hier_mats[1], sizeof(RwMatrix)) == 0);
    if (can_direct_indexed &&
        s_skin_vcache_frame == s_total_frames &&
        s_skin_vcache_gw == gw &&
        hier_matches_vcache &&
        s_skin_vcache_mod == mod_key &&
        s_skin_vcache_ptr != NULL)
    {
        profile.route(PSP_SKIN_REUSE, profile_flags);
        profile.next(PSP_SKIN_SUBMIT);
        if (model_ltm && !is_identity_rwmat(model_ltm))
        {
            ScePspFMatrix4 psp_model;
            psp_rwmat_to_cam_rel(*model_ltm, s_cam_pos, psp_model);
            safe_gu_set_model_matrix(&psp_model);
            s_model_state = PSP_MODEL_CUSTOM;
        }
        else
        {
            ensure_world_model();
        }
        for (uint32_t mi = 0; mi < gw->skin_mat_num; ++mi)
        {
            uint32_t cnt = gw->skin_mat_counts[mi];
            if (cnt < 3) continue;
            RpMaterial* mat = geom->matList.materials[mi];
            RwTexture* tex = mat ? mat->texture : NULL;
            bind_psp_raster_fast(tex ? tex->raster : NULL, tex ? tex->filterAddressing : 0);
            sceGuDrawArray(GU_TRIANGLES,
                           GU_INDEX_16BIT | GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_3D,
                           (int)cnt,
                           gw->skin_mat_indices + gw->skin_mat_offsets[mi], s_skin_vcache_ptr);
            note_tex_draw();
            s_cur_stats.draws++;
            s_cur_stats.submitted_tris += cnt / 3u;
        }
        s_cur_stats.skinned_draws++;
        if (time_skin) s_cur_stats.skin_us += (uint32_t)(platform_time_us() - t_skin0);
        return;
    }

    // Reuse already-skinned s_skin_buf for double-pass CPU-clipped alpha skins (pre_cls == 0).
    const bool reuse_cpu_skin_buf = (!can_direct_indexed && hier_mats != NULL &&
        s_skin_cpu_vcache_frame == s_total_frames &&
        s_skin_cpu_vcache_gw == gw &&
        s_skin_cpu_vcache_hier == hier_mats &&
        s_skin_cpu_vcache_baked == bake_model_ltm &&
        (!bake_model_ltm || (model_ltm != NULL &&
            s_skin_cpu_vcache_ltm_pos.x == model_ltm->pos.x &&
            s_skin_cpu_vcache_ltm_pos.y == model_ltm->pos.y &&
            s_skin_cpu_vcache_ltm_pos.z == model_ltm->pos.z)) &&
        memcmp(&s_skin_cpu_vcache_m0, &hier_mats[0], sizeof(RwMatrix)) == 0 &&
        (num_bones <= 1 || memcmp(&s_skin_cpu_vcache_m1, &hier_mats[1], sizeof(RwMatrix)) == 0));

    if (reuse_cpu_skin_buf)
    {
        profile.route(PSP_SKIN_REUSE, profile_flags);
        profile.next(PSP_SKIN_SUBMIT);
        const int cls_cached = s_skin_cpu_vcache_cls;
        const unsigned gmask_cached = s_skin_cpu_vcache_gmask;
        if (cls_cached == 1 && has_idx_cache && num_verts <= CLIP_SCRATCH_VERTS)
        {
            ensure_clip_space(num_verts);
            BfVertex* dst = s_clip_buf + s_clip_used;
            psp_copy_verts_cam_rel(dst, s_skin_buf, (size_t)num_verts, s_cam_pos);
            writeback_clip_range(dst, (size_t)num_verts * sizeof(BfVertex));
            ensure_cam_origin_model();
            for (uint32_t mi = 0; mi < gw->skin_mat_num; ++mi)
            {
                uint32_t cnt = gw->skin_mat_counts[mi];
                if (cnt < 3) continue;
                RpMaterial* mat = geom->matList.materials[mi];
                RwTexture* tex = mat ? mat->texture : NULL;
                bind_psp_raster_fast(tex ? tex->raster : NULL, tex ? tex->filterAddressing : 0);
                set_hw_modulate(mat ? &mat->color : NULL);
                sceGuDrawArray(GU_TRIANGLES,
                               GU_INDEX_16BIT | GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_3D,
                               (int)cnt,
                               gw->skin_mat_indices + gw->skin_mat_offsets[mi], dst);
                note_tex_draw();
                s_cur_stats.draws++;
                s_cur_stats.submitted_tris += cnt / 3u;
            }
            disable_hw_modulate();
            s_clip_used += num_verts;
            s_cur_stats.skinned_draws++;
            if (time_skin) s_cur_stats.skin_us += (uint32_t)(platform_time_us() - t_skin0);
            return;
        }
        if (has_idx_cache)
        {
            BfVertex* const s_tri_tmp = s_world_tri_tmp;
            for (uint32_t mi = 0; mi < gw->skin_mat_num; ++mi)
            {
                uint32_t cnt = gw->skin_mat_counts[mi];
                if (cnt < 3) continue;
                RpMaterial* mat = geom->matList.materials[mi];
                RwTexture* tex = mat ? mat->texture : NULL;
                bind_psp_raster_fast(tex ? tex->raster : NULL, tex ? tex->filterAddressing : 0);
                set_hw_modulate(mat ? &mat->color : NULL);
                const uint16_t* idx = gw->skin_mat_indices + gw->skin_mat_offsets[mi];
                size_t batch_used = 0;
                for (uint32_t k = 0; k < cnt; ++k)
                {
                    s_tri_tmp[batch_used++] = s_skin_buf[idx[k]];
                    if (batch_used >= 1536)
                    {
                        draw_world_triangles_clipped_masked(s_tri_tmp, batch_used, cls_cached == 0, gmask_cached);
                        batch_used = 0;
                    }
                }
                if (batch_used > 0)
                {
                    draw_world_triangles_clipped_masked(s_tri_tmp, batch_used, cls_cached == 0, gmask_cached);
                }
            }
            disable_hw_modulate();
            s_cur_stats.skinned_draws++;
            if (time_skin) s_cur_stats.skin_us += (uint32_t)(platform_time_us() - t_skin0);
            return;
        }
    }

    profile.next(PSP_SKIN_VERTICES);
    BfVertex* dst_verts = s_skin_buf;
    if (can_direct_indexed)
    {
        ensure_clip_space(num_verts);
        dst_verts = s_clip_buf + s_clip_used;
    }

    if (gw->skin_bone_starts != NULL && num_bones > 0)
    {
        // Pure scalar MIPS FPU bone-sorted CPU skinning (zero VFPU hazards on PSP-3000):
        // 1) Rigid 1-bone vertices grouped by bone index.
        const PspSkinRigidVert* rigid_src = (const PspSkinRigidVert*)gw->skin_rigid_verts;
        const uint16_t* bstarts = gw->skin_bone_starts;
        if (rigid_src && gw->skin_rigid_count > 0)
        {
            if (!apply_uniform_mod)
            {
                for (RwUInt32 b = 0; b < num_bones; ++b)
                {
                    uint32_t v0 = bstarts[b];
                    uint32_t v1 = bstarts[b + 1];
                    if (v0 >= v1) continue;
                    const ScePspFMatrix4& m = s_bone_mats[b];
                    const PspSkinRigidVert* sv = rigid_src + v0;
                    const PspSkinRigidVert* sv_end = rigid_src + v1;
                    BfVertex* dv = dst_verts + v0;
                    for (; sv < sv_end; ++sv, ++dv)
                    {
                        dv->u = sv->u;
                        dv->v = sv->v;
                        dv->color = sv->color;
                        psp_skin_xform_point(m, sv->x, sv->y, sv->z, dv->x, dv->y, dv->z);
                    }
                }
            }
            else
            {
                const uint32_t mr = uniform_mod_col->red;
                const uint32_t mg = uniform_mod_col->green;
                const uint32_t mb = uniform_mod_col->blue;
                const uint32_t ma = uniform_mod_col->alpha;
                const bool alpha_only = (mr == 255u && mg == 255u && mb == 255u);
                for (RwUInt32 b = 0; b < num_bones; ++b)
                {
                    uint32_t v0 = bstarts[b];
                    uint32_t v1 = bstarts[b + 1];
                    if (v0 >= v1) continue;
                    const ScePspFMatrix4& m = s_bone_mats[b];
                    const PspSkinRigidVert* sv = rigid_src + v0;
                    const PspSkinRigidVert* sv_end = rigid_src + v1;
                    BfVertex* dv = dst_verts + v0;
                    if (alpha_only)
                    {
                        for (; sv < sv_end; ++sv, ++dv)
                        {
                            uint32_t c0 = sv->color;
                            dv->u = sv->u;
                            dv->v = sv->v;
                            dv->color = (c0 & 0x00FFFFFFu) | (div255_fast((c0 >> 24) * ma) << 24);
                            psp_skin_xform_point(m, sv->x, sv->y, sv->z, dv->x, dv->y, dv->z);
                        }
                    }
                    else
                    {
                        for (; sv < sv_end; ++sv, ++dv)
                        {
                            uint32_t c0 = sv->color;
                            dv->u = sv->u;
                            dv->v = sv->v;
                            dv->color = div255_fast((c0 & 0xFFu) * mr) |
                                        (div255_fast(((c0 >> 8) & 0xFFu) * mg) << 8) |
                                        (div255_fast(((c0 >> 16) & 0xFFu) * mb) << 16) |
                                        (div255_fast((c0 >> 24) * ma) << 24);
                            psp_skin_xform_point(m, sv->x, sv->y, sv->z, dv->x, dv->y, dv->z);
                        }
                    }
                }
            }
        }

        // 2) Multi-bone (2..4 weights) tail vertices from single contiguous 48-byte stream.
        const PspSkinBlendVert* blend_src = (const PspSkinBlendVert*)gw->skin_blend_verts;
        if (blend_src && gw->skin_blend_count > 0)
        {
            BfVertex* dv = dst_verts + gw->skin_rigid_count;
            for (uint32_t i = 0; i < gw->skin_blend_count; ++i, ++dv)
            {
                const PspSkinBlendVert& bv = blend_src[i];
                dv->u = bv.u;
                dv->v = bv.v;
                uint32_t c = bv.color;
                if (apply_uniform_mod)
                {
                    c = modulate_rgba((uint8_t)(c & 0xFFu), (uint8_t)((c >> 8) & 0xFFu),
                                      (uint8_t)((c >> 16) & 0xFFu), (uint8_t)((c >> 24) & 0xFFu),
                                      uniform_mod_col);
                }
                dv->color = c;

                const uint32_t packed = bv.bone_packed;
                const float w[4] = { bv.w0, bv.w1, bv.w2, bv.w3 };
                float ox = 0.0f, oy = 0.0f, oz = 0.0f, wsum = 0.0f;
                for (int k = 0; k < 4; ++k)
                {
                    const float wk = w[k];
                    if (wk <= 0.0001f) continue;
                    uint32_t bi = (packed >> (k * 8)) & 0xFFu;
                    if (bi >= num_bones) bi = 0;
                    float tx, ty, tz;
                    psp_skin_xform_point(s_bone_mats[bi], bv.x, bv.y, bv.z, tx, ty, tz);
                    ox += tx * wk;
                    oy += ty * wk;
                    oz += tz * wk;
                    wsum += wk;
                }
                if (wsum < 0.001f)
                {
                    psp_skin_xform_point(s_bone_mats[0], bv.x, bv.y, bv.z, ox, oy, oz);
                }
                dv->x = ox;
                dv->y = oy;
                dv->z = oz;
            }
        }
    }
    else
    {
        const RwV3d* src_pos = geom->morphTarget[0].verts;
        const RwTexCoords* src_uv = geom->texCoords[0];
        const uint32_t* baked_col = gw->skin_baked_colors;
        const RwUInt32* b_indices = skin->vertexBoneIndices;
        const RwMatrixWeights* b_weights = skin->vertexBoneWeights;

        // Fallback ungrouped scalar MIPS FPU path
        for (RwUInt32 i = 0; i < num_verts; ++i)
        {
            const RwV3d& p = src_pos[i];
            BfVertex& dv = dst_verts[i];
            dv.u = src_uv ? src_uv[i].u : 0.0f;
            dv.v = src_uv ? src_uv[i].v : 0.0f;
            uint32_t c = baked_col ? baked_col[i] : 0xFFFFFFFFu;
            if (apply_uniform_mod)
            {
                c = modulate_rgba((uint8_t)(c & 0xFFu), (uint8_t)((c >> 8) & 0xFFu),
                                  (uint8_t)((c >> 16) & 0xFFu), (uint8_t)((c >> 24) & 0xFFu), uniform_mod_col);
            }
            dv.color = c;

            if (b_indices && b_weights && num_bones > 0)
            {
                uint32_t packed = b_indices[i];
                const RwMatrixWeights& bw = b_weights[i];
                if (bw.w1 <= 0.0001f && bw.w2 <= 0.0001f && bw.w3 <= 0.0001f)
                {
                    uint32_t bi = packed & 0xFFu;
                    if (bi >= num_bones) bi = 0;
                    psp_skin_xform_point(s_bone_mats[bi], p.x, p.y, p.z, dv.x, dv.y, dv.z);
                }
                else
                {
                    const float w[4] = { bw.w0, bw.w1, bw.w2, bw.w3 };
                    float ox = 0.0f, oy = 0.0f, oz = 0.0f, wsum = 0.0f;
                    for (int k = 0; k < 4; ++k)
                    {
                        const float wk = w[k];
                        if (wk <= 0.0001f) continue;
                        uint32_t bi = (packed >> (k * 8)) & 0xFFu;
                        if (bi >= num_bones) bi = 0;
                        float tx, ty, tz;
                        psp_skin_xform_point(s_bone_mats[bi], p.x, p.y, p.z, tx, ty, tz);
                        ox += tx * wk;
                        oy += ty * wk;
                        oz += tz * wk;
                        wsum += wk;
                    }
                    if (wsum < 0.001f)
                    {
                        psp_skin_xform_point(s_bone_mats[0], p.x, p.y, p.z, ox, oy, oz);
                    }
                    dv.x = ox;
                    dv.y = oy;
                    dv.z = oz;
                }
            }
            else if (bake_model_ltm)
            {
                dv.x = p.x * model_ltm->right.x + p.y * model_ltm->up.x + p.z * model_ltm->at.x + model_ltm->pos.x;
                dv.y = p.x * model_ltm->right.y + p.y * model_ltm->up.y + p.z * model_ltm->at.y + model_ltm->pos.y;
                dv.z = p.x * model_ltm->right.z + p.y * model_ltm->up.z + p.z * model_ltm->at.z + model_ltm->pos.z;
            }
            else
            {
                dv.x = p.x; dv.y = p.y; dv.z = p.z;
            }
        }
    }

    profile.next(PSP_SKIN_SUBMIT);
    if (can_direct_indexed)
    {
        writeback_clip_range(dst_verts, (size_t)num_verts * sizeof(BfVertex));
        s_skin_vcache_frame = s_total_frames;
        s_skin_vcache_gw = gw;
        s_skin_vcache_hier = hier_mats;
        s_skin_vcache_mod = mod_key;
        s_skin_vcache_ptr = dst_verts;
        if (hier_mats && num_bones > 0)
        {
            s_skin_vcache_m0 = hier_mats[0];
            if (num_bones > 1) s_skin_vcache_m1 = hier_mats[1];
        }
        if (model_ltm && !is_identity_rwmat(model_ltm))
        {
            ScePspFMatrix4 psp_model;
            psp_rwmat_to_cam_rel(*model_ltm, s_cam_pos, psp_model);
            safe_gu_set_model_matrix(&psp_model);
            s_model_state = PSP_MODEL_CUSTOM;
        }
        else
        {
            ensure_world_model();
        }
        for (uint32_t mi = 0; mi < gw->skin_mat_num; ++mi)
        {
            uint32_t cnt = gw->skin_mat_counts[mi];
            if (cnt < 3) continue;
            RpMaterial* mat = geom->matList.materials[mi];
            RwTexture* tex = mat ? mat->texture : NULL;
            bind_psp_raster_fast(tex ? tex->raster : NULL, tex ? tex->filterAddressing : 0);
            sceGuDrawArray(GU_TRIANGLES,
                           GU_INDEX_16BIT | GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_3D,
                           (int)cnt,
                           gw->skin_mat_indices + gw->skin_mat_offsets[mi], dst_verts);
            note_tex_draw();
            s_cur_stats.draws++;
            s_cur_stats.submitted_tris += cnt / 3u;
        }
        s_clip_used += num_verts;
        s_cur_stats.skinned_draws++;
        if (time_skin) s_cur_stats.skin_us += (uint32_t)(platform_time_us() - t_skin0);
        return;
    }

    // Frustum check whole skinned mesh; bypass CPU clip if safely inside 7x/12x guardband
    int cls = pre_cls;
    unsigned skin_guard_mask = 0x3Du;
    if (cls == 0)
    {
        BfBounds bounds;
        if (bf_vertex_bounds(s_skin_buf, num_verts, &bounds) < 0)
        {
            if (time_skin) s_cur_stats.skin_us += (uint32_t)(platform_time_us() - t_skin0);
            return;
        }
        cls = s_clip_planes_valid ? bf_bounds_classify(s_clip_planes, &bounds) : 1;
        if (cls < 0)
        {
            s_cur_stats.culled++;
            if (time_skin) s_cur_stats.skin_us += (uint32_t)(platform_time_us() - t_skin0);
            return;
        }
        if (s_csn_track_z)
        {
            csn_track_skinned_verts(s_skin_buf, num_verts);
        }
        if (cls == 0 && s_clip_planes_valid)
        {
            unsigned gmask = 0u;
            int gcls = bf_bounds_classify_mask(s_guard_planes, &bounds, &gmask);
            if (gcls < 0)
            {
                s_cur_stats.culled++;
                if (time_skin) s_cur_stats.skin_us += (uint32_t)(platform_time_us() - t_skin0);
                return;
            }
            gmask &= 0x3Du; // PSP GE hardware clips far Z
            if (gmask == 0u)
            {
                cls = 1;
                skin_guard_mask = 0u;
            }
            else
            {
                skin_guard_mask = gmask;
            }
        }
    }

    if (!can_direct_indexed && hier_mats != NULL)
    {
        s_skin_cpu_vcache_frame = s_total_frames;
        s_skin_cpu_vcache_gw = gw;
        s_skin_cpu_vcache_hier = hier_mats;
        s_skin_cpu_vcache_baked = bake_model_ltm;
        if (bake_model_ltm && model_ltm) s_skin_cpu_vcache_ltm_pos = model_ltm->pos;
        s_skin_cpu_vcache_m0 = hier_mats[0];
        if (num_bones > 1) s_skin_cpu_vcache_m1 = hier_mats[1];
        s_skin_cpu_vcache_cls = cls;
        s_skin_cpu_vcache_gmask = skin_guard_mask;
    }

    // Fast indexed path if post-skinning bounds proved inside guardband (GE handles material RGBA tint)
    if (cls == 1 && has_idx_cache && num_verts <= CLIP_SCRATCH_VERTS)
    {
        ensure_clip_space(num_verts);
        BfVertex* dst = s_clip_buf + s_clip_used;
        psp_copy_verts_cam_rel(dst, s_skin_buf, (size_t)num_verts, s_cam_pos);
        writeback_clip_range(dst, (size_t)num_verts * sizeof(BfVertex));
        ensure_cam_origin_model();
        for (uint32_t mi = 0; mi < gw->skin_mat_num; ++mi)
        {
            uint32_t cnt = gw->skin_mat_counts[mi];
            if (cnt < 3) continue;
            RpMaterial* mat = geom->matList.materials[mi];
            RwTexture* tex = mat ? mat->texture : NULL;
            bind_psp_raster_fast(tex ? tex->raster : NULL, tex ? tex->filterAddressing : 0);
            set_hw_modulate(mat ? &mat->color : NULL);
            sceGuDrawArray(GU_TRIANGLES,
                           GU_INDEX_16BIT | GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_3D,
                           (int)cnt,
                           gw->skin_mat_indices + gw->skin_mat_offsets[mi], dst);
            note_tex_draw();
            s_cur_stats.draws++;
            s_cur_stats.submitted_tris += cnt / 3u;
        }
        disable_hw_modulate();
        s_clip_used += num_verts;
        s_cur_stats.skinned_draws++;
        if (time_skin) s_cur_stats.skin_us += (uint32_t)(platform_time_us() - t_skin0);
        return;
    }

    BfVertex* const s_tri_tmp = s_world_tri_tmp; // 512 tris per batch

    // Prefer pre-grouped RpTriangle index cache (O(T) instead of O(M*T), ADC breaks already stripped).
    if (has_idx_cache)
    {
        for (uint32_t mi = 0; mi < gw->skin_mat_num; ++mi)
        {
            uint32_t cnt = gw->skin_mat_counts[mi];
            if (cnt < 3) continue;
            RpMaterial* mat = geom->matList.materials[mi];
            RwTexture* tex = mat ? mat->texture : NULL;
            bind_psp_raster_fast(tex ? tex->raster : NULL, tex ? tex->filterAddressing : 0);
            set_hw_modulate(mat ? &mat->color : NULL);
            const uint16_t* idx = gw->skin_mat_indices + gw->skin_mat_offsets[mi];
            size_t batch_used = 0;
            for (uint32_t k = 0; k < cnt; ++k)
            {
                s_tri_tmp[batch_used++] = s_skin_buf[idx[k]];
                if (batch_used >= 1536)
                {
                    draw_world_triangles_clipped_masked(s_tri_tmp, batch_used, cls == 0, skin_guard_mask);
                    batch_used = 0;
                }
            }
            if (batch_used > 0)
            {
                draw_world_triangles_clipped_masked(s_tri_tmp, batch_used, cls == 0, skin_guard_mask);
            }
        }
        disable_hw_modulate();
        s_cur_stats.skinned_draws++;
        if (time_skin) s_cur_stats.skin_us += (uint32_t)(platform_time_us() - t_skin0);
        return;
    }

    // Fallback: emit triangles per RpMesh (expanding strips or tri-lists; bit 0 = tristrip)
    RpMeshHeader* mh = geom->mesh;
    RpMesh* meshes = (RpMesh*)(mh + 1);
    bool is_strip = (mh->flags & 1u) != 0;

    for (RwUInt16 mi = 0; mi < mh->numMeshes; ++mi)
    {
        RpMesh& mesh = meshes[mi];
        if (!mesh.indices || mesh.numIndices < 3) continue;

        RpMaterial* mat = mesh.material;
        RwTexture* tex = mat ? mat->texture : NULL;
        bind_psp_raster_fast(tex ? tex->raster : NULL, tex ? tex->filterAddressing : 0);
        RwRGBA mcol_tmp;
        const RwRGBA* mcol = resolve_inst_mod_color(mat ? &mat->color : NULL, mcol_tmp);
        bool mod_col = mcol && (mcol->red != 255 || mcol->green != 255 || mcol->blue != 255 || mcol->alpha != 255);

        size_t batch_used = 0;
        if (is_strip)
        {
            for (RwUInt32 k = 0; k + 2 < mesh.numIndices; ++k)
            {
                RxVertexIndex i0 = mesh.indices[k];
                RxVertexIndex i1 = mesh.indices[k + 1];
                RxVertexIndex i2 = mesh.indices[k + 2];
                if (i0 == i1 || i1 == i2 || i0 == i2) continue;
                if (i0 >= num_verts || i1 >= num_verts || i2 >= num_verts) continue;

                RxVertexIndex tri[3];
                if (k & 1u) { tri[0] = i0; tri[1] = i2; tri[2] = i1; }
                else        { tri[0] = i0; tri[1] = i1; tri[2] = i2; }

                for (int c = 0; c < 3; ++c)
                {
                    BfVertex v = s_skin_buf[tri[c]];
                    if (mod_col)
                    {
                        v.color = modulate_rgba(v.color & 0xFFu, (v.color >> 8) & 0xFFu,
                                                (v.color >> 16) & 0xFFu, (v.color >> 24) & 0xFFu, mcol);
                    }
                    s_tri_tmp[batch_used++] = v;
                }
                if (batch_used >= 1536)
                {
                    draw_world_triangles_clipped(s_tri_tmp, batch_used, cls == 0);
                    batch_used = 0;
                }
            }
        }
        else
        {
            for (RwUInt32 k = 0; k + 2 < mesh.numIndices; k += 3)
            {
                RxVertexIndex i0 = mesh.indices[k];
                RxVertexIndex i1 = mesh.indices[k + 1];
                RxVertexIndex i2 = mesh.indices[k + 2];
                if (i0 >= num_verts || i1 >= num_verts || i2 >= num_verts) continue;
                RxVertexIndex tri[3] = { i0, i1, i2 };
                for (int c = 0; c < 3; ++c)
                {
                    BfVertex v = s_skin_buf[tri[c]];
                    if (mod_col)
                    {
                        v.color = modulate_rgba(v.color & 0xFFu, (v.color >> 8) & 0xFFu,
                                                (v.color >> 16) & 0xFFu, (v.color >> 24) & 0xFFu, mcol);
                    }
                    s_tri_tmp[batch_used++] = v;
                }
                if (batch_used >= 1536)
                {
                    draw_world_triangles_clipped(s_tri_tmp, batch_used, cls == 0);
                    batch_used = 0;
                }
            }
        }
        if (batch_used > 0)
        {
            draw_world_triangles_clipped(s_tri_tmp, batch_used, cls == 0);
        }
    }
    s_cur_stats.skinned_draws++;
    if (time_skin) s_cur_stats.skin_us += (uint32_t)(platform_time_us() - t_skin0);
}

static void draw_distance_horizon_fog()
{
    if (!s_im_buf || !gu_is_main_cam_active() || s_rtt_raster) return;
    float ys[4];
    unsigned char alphas[4];
    if (s_distance_full_bg)
    {
        const float h = (float)s_target_height;
        ys[0] = 0.0f; ys[1] = 0.0f; ys[2] = h; ys[3] = h;
        alphas[0] = 255; alphas[1] = 255; alphas[2] = 255; alphas[3] = 255;
    }
    else if (!psp_horizon_fog_bands(s_cam_at.y, s_cam_up.y, s_cam_tan_y,
                                    (float)s_target_height, ys, alphas))
        return;

    ensure_im_space(8u);
    PspIm2DVertexGu* dst = s_im_buf + s_im_used;
    const uint32_t rgb = ((s_distance_fog_argb & 0x00FF0000u) >> 16) |
                         (s_distance_fog_argb & 0x0000FF00u) |
                         ((s_distance_fog_argb & 0x000000FFu) << 16);
    const float w = (float)s_target_width;
    for (int i = 0; i < 4; ++i)
    {
        const uint32_t col = rgb | ((uint32_t)alphas[i] << 24);
        dst[i * 2 + 0].u = 0.0f; dst[i * 2 + 0].v = 0.0f;
        dst[i * 2 + 0].color = col;
        dst[i * 2 + 0].x = 0.0f; dst[i * 2 + 0].y = ys[i]; dst[i * 2 + 0].z = 0.0f;
        dst[i * 2 + 1].u = 0.0f; dst[i * 2 + 1].v = 0.0f;
        dst[i * 2 + 1].color = col;
        dst[i * 2 + 1].x = w;    dst[i * 2 + 1].y = ys[i]; dst[i * 2 + 1].z = 0.0f;
    }
    const psp_cache::GeReadView<PspIm2DVertexGu> published = psp_cache::publish(dst, 8u);

    if (s_tex_enabled)
    {
        sceGuDisable(GU_TEXTURE_2D);
        s_tex_enabled = false;
        s_bound_raster = NULL;
    }
    clear_pending_rs_raster();
    disable_hw_modulate();
    sceGuDisable(GU_FOG);
    sceGuDisable(GU_DEPTH_TEST);
    sceGuDepthMask(GU_TRUE);
    sceGuDisable(GU_CULL_FACE);
    sceGuDisable(GU_ALPHA_TEST);
    sceGuShadeModel(GU_SMOOTH);
    sceGuEnable(GU_BLEND);
    sceGuBlendFunc(GU_ADD, GU_SRC_ALPHA, GU_ONE_MINUS_SRC_ALPHA, 0, 0);
    apply_gu_dither_state(true);

    sceGuDrawArray(GU_TRIANGLE_STRIP,
                   GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_2D,
                   8, NULL, published.data());
    note_tex_draw();
    s_im_used += 8u;

    sceGuEnable(GU_ALPHA_TEST);
    s_cull_mode = 0;
    reset_gu_state_cache();
    apply_gu_depth_state();
    apply_blend_state();
}

} // namespace

void psp_ui::projection_window(float& x, float& y)
{
    x = s_cam_tan_x;
    y = s_cam_tan_y;
}

extern "C" {

__attribute__((optimize("Os")))
void psp_gu_init(void)
{
    if (s_gu_initialized) return;

    const bool use_tb = s_triple_buffer_config;
    (void)psp_edram_init(use_tb ? 1 : 0);
    s_edram_layout = *psp_edram_get_layout();
    uint8_t* const edram_base = (uint8_t*)sceGeEdramGetAddr();
    s_rtt_offset = s_edram_layout.rtt_offset;
    if (edram_base && s_edram_layout.list_bytes >= 512u)
    {
        s_gu_list_ptr = (unsigned int*)(edram_base + s_edram_layout.list_offset);
        s_gu_list_bytes = s_edram_layout.list_bytes;
    }
    else
    {
        if (!s_gu_list_fallback)
        {
            s_gu_list_fallback = (unsigned int*)memalign(64, (size_t)GU_LIST_WORDS * 4u);
        }
        s_gu_list_ptr = s_gu_list_fallback;
        s_gu_list_bytes = s_gu_list_fallback ? ((uint32_t)GU_LIST_WORDS * 4u) : 0u;
    }

    FILE* ge_batch_off = fopen("gebatch-off.txt", "rb");
    FILE* ge_cache_off = fopen("gecache-off.txt", "rb");
    psp_ge_submit_configure(s_gu_list_ptr, s_gu_list_bytes, !ge_batch_off, !ge_cache_off);
    if (ge_batch_off) fclose(ge_batch_off);
    if (ge_cache_off) fclose(ge_cache_off);
    FILE* ge_kick_file = fopen("gekick.txt", "rb");
    if (ge_kick_file)
    {
        char text[64] = {};
        size_t size = fread(text, 1, sizeof(text) - 1, ge_kick_file);
        fclose(ge_kick_file);
        if (size > 0)
        {
            char* p = text;
            while (*p && isspace((unsigned char)*p)) ++p;
            if (strncmp(p, "auto", 4) == 0)
            {
                unsigned bd = 32u;
                while (*p && !isspace((unsigned char)*p)) ++p;
                unsigned long parsed = strtoul(p, NULL, 10);
                if (parsed >= 1u && parsed <= 1000000u) bd = (unsigned)parsed;
                psp_ge_submit_set_adaptive(true, bd);
                platform_log("GeKick: mode=auto batch_draws=%u", bd);
            }
            else if (strncmp(p, "default", 7) == 0 || strncmp(p, "early", 5) == 0)
            {
                psp_ge_submit_set_kick_policy(4u, 12u, false);
                platform_log("GeKick: mode=early first_kick=4 batch_draws=12");
            }
            else if (strncmp(p, "finish", 6) == 0)
            {
                psp_ge_submit_set_kick_policy(0xFFFFFFFFu, 0xFFFFFFFFu, false);
                platform_log("GeKick: mode=finish");
            }
            else if (strncmp(p, "after-env", 9) == 0 || strncmp(p, "env", 3) == 0)
            {
                unsigned bd = 32u;
                while (*p && !isspace((unsigned char)*p)) ++p;
                unsigned long parsed = strtoul(p, NULL, 10);
                if (parsed >= 1u && parsed <= 1000000u) bd = (unsigned)parsed;
                psp_ge_submit_set_kick_policy(0xFFFFFFFFu, bd, true);
                platform_log("GeKick: mode=after-env batch_draws=%u", bd);
            }
            else
            {
                char* end1 = NULL;
                unsigned long fk = strtoul(p, &end1, 10);
                if (end1 != p && fk >= 1u)
                {
                    unsigned bd = 12u;
                    char* end2 = NULL;
                    unsigned long parsed = strtoul(end1, &end2, 10);
                    if (end2 != end1 && parsed >= 1u) bd = (unsigned)parsed;
                    psp_ge_submit_set_kick_policy((unsigned)fk, bd, false);
                    platform_log("GeKick: mode=custom first_kick=%u batch_draws=%u", (unsigned)fk, bd);
                }
            }
        }
    }
    else
    {
        psp_ge_submit_set_adaptive(true, 32u);
        platform_log("GeKick: mode=auto batch_draws=32 (default)");
    }
    FILE* strips_off = fopen("worldstrip-off.txt", "rb");
    s_ordered_strips_enabled = strips_off == NULL;
    platform_log("WorldStrip: enabled=%d", s_ordered_strips_enabled ? 1 : 0);
    if (strips_off) fclose(strips_off);

    if (edram_base && s_edram_layout.clip_bytes >= CLIP_SCRATCH_VERTS * sizeof(BfVertex))
    {
        s_clip_buf_uncached = (s_edram_layout.clip_uncached != 0u);
        uintptr_t clip_addr = (uintptr_t)(edram_base + s_edram_layout.clip_offset);
        if (s_clip_buf_uncached) clip_addr |= 0x40000000u;
        s_clip_buf = (BfVertex*)clip_addr;
        s_clip_buf_owned = false;
    }
    else
    {
        s_clip_buf_uncached = false;
        s_clip_buf = (BfVertex*)platform_allocate(CLIP_SCRATCH_VERTS * sizeof(BfVertex));
        s_clip_buf_owned = true;
    }
    // s_skin_buf stays in main DDR RAM: it is CPU-only scratch never passed directly to GE.
    s_skin_buf = (BfVertex*)platform_allocate(SKIN_SCRATCH_VERTS * sizeof(BfVertex));
    if (edram_base && s_edram_layout.im_bytes >= IM_SCRATCH_VERTS * sizeof(PspIm2DVertexGu))
    {
        s_im_buf = (PspIm2DVertexGu*)(edram_base + s_edram_layout.im_offset);
        s_im_buf_owned = false;
    }
    else
    {
        s_im_buf = (PspIm2DVertexGu*)platform_allocate(IM_SCRATCH_VERTS * sizeof(PspIm2DVertexGu));
        s_im_buf_owned = true;
    }
    if (!s_vfpu_ctx)
    {
        s_vfpu_ctx = pspvfpu_initcontext();
    }

    s_vram_tex_offset = s_edram_layout.vram_offset;
    s_vram_tex_budget = s_edram_layout.vram_bytes;
    sceGuInit();
    (void)psp_edram_verify_after_event("sceGuInit");
    sceGuStart(GU_DIRECT, s_gu_list_ptr);
    sceGuDrawBuffer(GU_PSM_5650, (void*)0, PSP_BUF_STRIDE);
    sceGuDispBuffer(PSP_SCR_WIDTH, PSP_SCR_HEIGHT, (void*)(uintptr_t)PSP_COLOR_BYTES, PSP_BUF_STRIDE);
    sceGuDepthBuffer((void*)(uintptr_t)s_edram_layout.depth_offset, PSP_BUF_STRIDE);
    sceGuOffset(2048 - PSP_SCR_WIDTH / 2, 2048 - PSP_SCR_HEIGHT / 2);
    sceGuViewport(2048, 2048, PSP_SCR_WIDTH, PSP_SCR_HEIGHT);
    sceGuDepthRange(65535, 0);
    sceGuDepthOffset(0);
    s_depth_offset = 0;
    sceGuScissor(0, 0, PSP_SCR_WIDTH, PSP_SCR_HEIGHT);
    sceGuEnable(GU_SCISSOR_TEST);
    static const ScePspIMatrix4 kBayer4x4 = {
        { -4,  0, -3,  1 },
        {  2, -2,  3, -1 },
        { -3,  1, -4,  0 },
        {  3, -1,  2, -2 }
    };
    sceGuSetDither(&kBayer4x4);
    sceGuEnable(GU_DITHER);
    s_bad_ge_matrices = 0;
    sceGuDepthFunc(GU_GEQUAL);
    sceGuEnable(GU_DEPTH_TEST);
    sceGuDepthMask(GU_FALSE);
    sceGuPixelMask(0u);
    s_gu_pixel_mask = 0u;
    sceGuFrontFace(GU_CW);
    sceGuDisable(GU_CULL_FACE);
    sceGuEnable(GU_CLIP_PLANES);
    sceGuEnable(GU_BLEND);
    sceGuBlendFunc(GU_ADD, GU_SRC_ALPHA, GU_ONE_MINUS_SRC_ALPHA, 0, 0);
    apply_gu_dither_state(true);
    reset_gu_state_cache();
    s_gu_tex_q16_active = false;
    reapply_uv_xform_hw();
    sceGuEnable(GU_ALPHA_TEST);
    sceGuAlphaFunc(GU_GREATER, 0, 0xFF);
    sceGuShadeModel(GU_SMOOTH);
    init_hw_modulate_state();
    {
        ScePspFMatrix4 ident;
        memset(&ident, 0, sizeof(ident));
        ident.x.x = 1.0f;
        ident.y.y = 1.0f;
        ident.z.z = 1.0f;
        ident.w.w = 1.0f;
        for (int b = 0; b < 8; ++b)
        {
            sceGuBoneMatrix(b, &ident);
        }
        invalidate_gu_bone_slots();
    }
    sceGuDisable(GU_FOG);
    sceGuFinish();
    sceGuSync(GU_SYNC_FINISH, GU_SYNC_WHAT_DONE);
    sceDisplayWaitVblankStart();
    sceGuDisplay(GU_TRUE);

    memset(&s_cur_stats, 0, sizeof(s_cur_stats));
    memset(&s_last_stats, 0, sizeof(s_last_stats));
    memset(s_render_states, 0, sizeof(s_render_states));
    s_render_states[rwRENDERSTATEZTESTENABLE] = (void*)TRUE;
    s_render_states[rwRENDERSTATEZWRITEENABLE] = (void*)TRUE;
    s_render_states[rwRENDERSTATEVERTEXALPHAENABLE] = (void*)TRUE;
    s_render_states[rwRENDERSTATESRCBLEND] = (void*)rwBLENDSRCALPHA;
    s_render_states[rwRENDERSTATEDESTBLEND] = (void*)rwBLENDINVSRCALPHA;
    s_render_states[rwRENDERSTATESHADEMODE] = (void*)rwSHADEMODEGOURAUD;
    s_render_states[rwRENDERSTATECULLMODE] = (void*)rwCULLMODECULLNONE;
    s_total_frames = 0;
    s_anim_lod.reset();
    memset(s_bone_lru, 0, sizeof(s_bone_lru));
    s_im3d_idx_used = 0;
    s_static_world_scope = false;
    s_gu_initialized = true;
    s_gu_list_open = false;
    s_gu_power_quiesced = 1;
    s_gu_suspend_quiesces = 0u;
    platform_register_ge_suspend_hook(psp_gu_wait_power_quiesce);
    s_in_frame = false;
    s_async_present.reset(s_async_present_config);
    const uint32_t init_vc = (uint32_t)sceDisplayGetVcount();
    s_triple_buffer.reset(use_tb, init_vc);
    s_db_last_present_vcount = init_vc;
    s_db_has_presented = false;
    s_active_cam = NULL;
    s_rtt_raster = NULL;
    s_screen_draw_buffer = NULL;
    s_bound_raster = NULL;
    s_bound_filter_addr = 0xFFFFFFFFu;
    s_bound_palette = NULL;
    s_tex_enabled = false;
    clear_pending_rs_raster();
    s_model_state = PSP_MODEL_CUSTOM;
    s_cull_mode = 0;
    s_vram_base = (uint8_t*)sceGeEdramGetAddr() + s_vram_tex_offset;
    s_vram_cache.reset(s_vram_tex_budget);
    s_vram_reset_pending = false;
    s_bound_in_vram = false;
    s_vram_total_hits = 0;
    s_vram_total_misses = 0;
    s_vram_total_main_ram_draws = 0;
    s_vram_total_oversized = 0;
    platform_log("psp_gu_init: GU initialized (480x272 PSM_5650, triple_buf=%d, vram_tex=%uKiB, scratch=%uKiB)",
                 use_tb ? 1 : 0,
                 (unsigned)(s_vram_tex_budget / 1024U),
                 (unsigned)((CLIP_SCRATCH_VERTS * sizeof(BfVertex) +
                             SKIN_SCRATCH_VERTS * sizeof(BfVertex) +
                             IM_SCRATCH_VERTS * sizeof(PspIm2DVertexGu)) / 1024U));
    {
        PspEdramStats est = {};
        psp_edram_get_stats(&est);
        platform_log("Edram: active=%uKiB(4m=%u) init=%uKiB mode=%u model=%d selftest=%u nid=0x%08X reason=%s "
                     "zones(fb=%u/%u rtt=%u/%u(ovl=%u) list=%u/%u clip=%u/%u(uc=%u) im=%u/%u vram=%u/%u) ddr_saved=%uKiB",
                     (unsigned)(s_edram_layout.edram_bytes / 1024u),
                     (unsigned)est.active_4m,
                     (unsigned)(est.initial_size / 1024u),
                     (unsigned)est.configured_mode,
                     (int)est.model,
                     (unsigned)est.selftest_ok,
                     (unsigned)est.setsize_nid,
                     est.reason ? est.reason : "?",
                     (unsigned)(s_edram_layout.fb_offset / 1024u), (unsigned)(s_edram_layout.fb_bytes / 1024u),
                     (unsigned)(s_edram_layout.rtt_offset / 1024u), (unsigned)(s_edram_layout.rtt_bytes / 1024u),
                     (unsigned)s_edram_layout.rtt_overlaps_vram,
                     (unsigned)(s_edram_layout.list_offset / 1024u), (unsigned)(s_edram_layout.list_bytes / 1024u),
                     (unsigned)(s_edram_layout.clip_offset / 1024u), (unsigned)(s_edram_layout.clip_bytes / 1024u),
                     (unsigned)s_edram_layout.clip_uncached,
                     (unsigned)(s_edram_layout.im_offset / 1024u), (unsigned)(s_edram_layout.im_bytes / 1024u),
                     (unsigned)(s_edram_layout.vram_offset / 1024u), (unsigned)(s_edram_layout.vram_bytes / 1024u),
                     (unsigned)((s_edram_layout.clip_bytes + s_edram_layout.im_bytes) / 1024u));
    }
}

void psp_gu_vram_invalidate(void)
{
    s_vram_reset_pending = true;
}

void psp_gu_vram_release(void* vram_ptr)
{
    sync_async_ge_early();
    if (!s_vram_base || !vram_ptr) return;
    uintptr_t base = (uintptr_t)s_vram_base;
    uintptr_t ptr = (uintptr_t)vram_ptr;
    if (ptr < base || ptr >= base + s_vram_tex_budget) return;
    s_vram_cache.release_offset((uint32_t)(ptr - base));
}

void psp_gu_on_raster_destroy(RwRaster* raster)
{
    sync_async_ge_early();
    if (!raster) return;
    if (s_render_states[rwRENDERSTATETEXTURERASTER] == raster)
    {
        s_render_states[rwRENDERSTATETEXTURERASTER] = NULL;
    }
    if (s_pending_rs_raster == raster)
    {
        clear_pending_rs_raster();
    }
    if (s_bound_raster == raster)
    {
        s_bound_raster = NULL;
        s_bound_palette = NULL;
        s_bound_in_vram = false;
        s_bound_unbacked_raster = false;
    }
    else if (raster->palette && s_bound_palette == raster->palette)
    {
        s_bound_palette = NULL;
    }
}

void psp_gu_wait_idle_for_rebase(void)
{
    finish_async_present_if_pending();
}

void psp_gu_on_scene_change(void)
{
    finish_async_present_if_pending();
    s_anim_lod.reset();
    if (s_ambient_pose_cache.draws || s_ambient_pose_cache.bakes)
    {
        platform_log("AmbientPose: arch=%u draws=%u bakes=%u",
                     (unsigned)s_ambient_pose_cache.arch_count,
                     (unsigned)s_ambient_pose_cache.draws,
                     (unsigned)s_ambient_pose_cache.bakes);
        s_ambient_pose_cache.draws = 0u;
        s_ambient_pose_cache.bakes = 0u;
    }
    s_ambient_pose_cache.release_all(platform_free);
    psp_gu_pause_cache_release();
    if (s_adaptive_distance.is_adaptive())
    {
        s_adaptive_distance.on_scene_change();
        s_draw_distance.configured = s_adaptive_distance.current;
    }
    memset(s_bone_lru, 0, sizeof(s_bone_lru));
    s_bone_cache_frame = 0xFFFFFFFFu;
    s_bone_cache_hier = NULL;
    s_bone_cache_inv = NULL;
    s_bone_cache_count = 0;
    s_bone_cache_mask = 0;
    invalidate_gu_bone_slots();
    s_skin_vcache_frame = 0xFFFFFFFFu;
    s_skin_vcache_gw = NULL;
    s_skin_vcache_hier = NULL;
    s_skin_vcache_ptr = NULL;
    s_skin_cpu_vcache_frame = 0xFFFFFFFFu;
    s_skin_cpu_vcache_gw = NULL;
    s_skin_cpu_vcache_hier = NULL;
    s_inst_mod.active = false;
    s_inst_mod.has_rgb = false;
    s_inst_mod.has_alpha = false;
    s_bound_raster = NULL;
    s_bound_palette = NULL;
    s_bound_in_vram = false;
    s_bound_unbacked_raster = false;
    s_render_states[rwRENDERSTATETEXTURERASTER] = NULL;
    clear_pending_rs_raster();
    s_rebegin_valid = false;
    s_csn_prev_valid = false;
    s_csn_track_z = false;
    s_csn_active_frame = false;
    s_csn_near_z = 0.35f;
    s_csn_prev_min_z = 1e9f;
    s_csn_cur_min_z = 1e9f;
    s_vram_reset_pending = false;
    bump_cull_epoch();
}

void psp_gu_camera_texture_reserve(int delta)
{
    s_camera_textures += delta;
    if (s_camera_textures < 0) s_camera_textures = 0;
}

void psp_gu_geometry_release_tint(RpGeometry* geom)
{
    sync_async_ge_early();
    if (s_gu_list_open) flush_gu_midframe();
    if (geom) {
        PspGeometryWrap* gw = (PspGeometryWrap*)geom;
        release_ordered_strips(gw);
        if (s_skin_vcache_gw == gw)
        {
            s_skin_vcache_frame = 0xFFFFFFFFu;
            s_skin_vcache_gw = NULL;
            s_skin_vcache_hier = NULL;
            s_skin_vcache_ptr = NULL;
        }
        if (s_skin_cpu_vcache_gw == gw)
        {
            s_skin_cpu_vcache_frame = 0xFFFFFFFFu;
            s_skin_cpu_vcache_gw = NULL;
            s_skin_cpu_vcache_hier = NULL;
        }
    }
}

void psp_gu_on_hierarchy_destroy(RpHAnimHierarchy* hierarchy)
{
    sync_async_ge_early();
    if (!hierarchy || !hierarchy->pMatrixArray) return;
    const RwMatrix* mats = hierarchy->pMatrixArray;
    if (s_gu_list_open &&
        (s_bone_cache_hier == mats || s_skin_vcache_hier == mats || s_skin_cpu_vcache_hier == mats))
    {
        flush_gu_midframe();
    }
    if (s_bone_cache_hier == mats)
    {
        s_bone_cache_frame = 0xFFFFFFFFu;
        s_bone_cache_hier = NULL;
        s_bone_cache_inv = NULL;
        s_bone_cache_count = 0;
        s_bone_cache_mask = 0;
    }
    {
        PspBoneLruSlot& lru = s_bone_lru[psp_bone_cache_slot_index(mats)];
        if (lru.hier == mats) memset(&lru, 0, sizeof(lru));
    }
    if (s_skin_vcache_hier == mats)
    {
        s_skin_vcache_frame = 0xFFFFFFFFu;
        s_skin_vcache_hier = NULL;
        s_skin_vcache_ptr = NULL;
    }
    if (s_skin_cpu_vcache_hier == mats)
    {
        s_skin_cpu_vcache_frame = 0xFFFFFFFFu;
        s_skin_cpu_vcache_hier = NULL;
    }
    invalidate_gu_bone_slots();
}

void psp_gu_set_fbmsk(uint32_t abgr)
{
    if (!s_gu_initialized || !s_gu_list_open)
    {
        s_gu_pixel_mask = abgr;
        return;
    }
    if (s_gu_pixel_mask == abgr) return;
    sceGuPixelMask(abgr);
    s_gu_pixel_mask = abgr;
}

void psp_gu_prewarm_skin_cache(PspGeometryWrap* gw)
{
    if (!gw || !gw->skin || gw->skin_cache_ready || gw->skin_morph_dynamic) return;
    if (gw->geom.numVertices <= 0 || (gw->geom.flags & rpGEOMETRYNATIVE)) return;
    build_skin_cache(gw);
    if (gw->skin_cache_from_baked) ++s_skin_prewarm_baked;
    else ++s_skin_prewarm_built;
}

void psp_gu_get_skin_prewarm_stats(uint32_t* baked_out, uint32_t* built_out)
{
    if (baked_out) *baked_out = s_skin_prewarm_baked;
    if (built_out) *built_out = s_skin_prewarm_built;
}

void psp_gu_geometry_on_lock(RpGeometry* geom, RwInt32 lockMode)
{
    if (!geom) return;
    PspGeometryWrap* gw = (PspGeometryWrap*)geom;
    gw->last_lock_mode = (uint32_t)lockMode;
    // Capture 3 anchor UVs once before the first texcoord-only lock (0x10 = rpGEOMETRYLOCKTEXCOORDS1)
    // so UVAModelInfo / cruise_bubble uniform UV scrolls run in GE hardware without early_ge_sync stalls.
    if ((uint32_t)lockMode == 0x10u && !gw->uva_base_saved &&
        geom->texCoords[0] != NULL && geom->numVertices > 0)
    {
        const int nv = geom->numVertices;
        const int idx[3] = { 0, nv >> 1, nv - 1 };
        for (int k = 0; k < 3; ++k)
        {
            gw->uva_base_uv[k][0] = geom->texCoords[0][idx[k]].u;
            gw->uva_base_uv[k][1] = geom->texCoords[0][idx[k]].v;
        }
        gw->uva_base_saved = 1;
    }
}

void psp_gu_geometry_on_verts_modified(RpGeometry* geom)
{
    if (!geom) return;
    PspGeometryWrap* gw = (PspGeometryWrap*)geom;
    // Fast path for uniform UV scrolls (UVAModelInfo::Refresh for Slick oil shields, oil puddles/globs/bursts,
    // tubelet/duplotron blasts, and Cruise Bubble wind): keep immutable PSK1 HW-skin and PSP1 v6 buffers intact
    // and apply the uniform offset in GE hardware via sceGuTexOffset — zero early_ge_sync, zero CPU-skin fallback.
    if (gw->last_lock_mode == 0x10u && gw->uva_base_saved &&
        gw->uva_offset_mode != 2u && !gw->skin_morph_dynamic &&
        geom->texCoords[0] != NULL && geom->numVertices > 0)
    {
        const int nv = geom->numVertices;
        const int idx[3] = { 0, nv >> 1, nv - 1 };
        const float du0 = geom->texCoords[0][idx[0]].u - gw->uva_base_uv[0][0];
        const float dv0 = geom->texCoords[0][idx[0]].v - gw->uva_base_uv[0][1];
        bool uniform = isfinite(du0) && isfinite(dv0);
        for (int k = 1; uniform && k < 3; ++k)
        {
            const float duk = geom->texCoords[0][idx[k]].u - gw->uva_base_uv[k][0];
            const float dvk = geom->texCoords[0][idx[k]].v - gw->uva_base_uv[k][1];
            if (fabsf(duk - du0) > 1e-4f || fabsf(dvk - dv0) > 1e-4f)
                uniform = false;
        }
        if (uniform)
        {
            gw->uva_offset_mode = 1u;
            gw->uva_u_off = du0;
            gw->uva_v_off = dv0;
            return;
        }
        gw->uva_offset_mode = 2u;
    }
    // GE never reads geom->morphTarget[0].verts or geom->texCoords[0] directly; dynamic CPU morph/fallback
    // paths copy into the current frame's s_clip_buf. Repeated unlocks on an already-dynamic geometry need no GE sync.
    if (gw->skin_morph_dynamic) return;
    gw->skin_morph_dynamic = 1;
    gw->uva_offset_mode = 0u;
    // Non-skinned PSP1 geometries switch to draw_static_geom_cpu_fallback without freeing
    // psp_gu_data, so no GE sync or mid-frame DMA flush is required on unlocks.
    if (!gw->skin || !gw->skin_cache_ready) return;
    // Drain pending async GE and open display list once before freeing skin_* buffers that GE DMA may still read.
    sync_async_ge_early();
    if (s_gu_list_open) flush_gu_midframe();
    // Drop bone-sorted / HW-skin vertex copies once so cutscene JDelta/MorphTarget updates
    // read fresh geom->morphTarget[0].verts directly with zero per-frame reallocations.
    if (gw->skin_cache_from_baked)
    {
        gw->skin_baked_colors = NULL;
        gw->skin_hw_batch_verts = NULL;
        gw->skin_hw_batches = NULL;
        gw->skin_inv_binds_psp = NULL;
        gw->skin_bone_bounds = NULL;
        gw->skin_cache_from_baked = 0;
    }
    else
    {
        if (gw->skin_baked_colors) { RwFree(gw->skin_baked_colors); gw->skin_baked_colors = NULL; }
        if (gw->skin_hw_batch_verts) { RwFree(gw->skin_hw_batch_verts); gw->skin_hw_batch_verts = NULL; }
        if (gw->skin_hw_batches) { RwFree(gw->skin_hw_batches); gw->skin_hw_batches = NULL; }
        if (gw->skin_inv_binds_psp){ RwFree(gw->skin_inv_binds_psp);gw->skin_inv_binds_psp = NULL; }
        if (gw->skin_bone_bounds)  { RwFree(gw->skin_bone_bounds);  gw->skin_bone_bounds = NULL; }
    }
    if (gw->skin_mat_indices)  { RwFree(gw->skin_mat_indices);  gw->skin_mat_indices = NULL; }
    if (gw->skin_mat_offsets)  { RwFree(gw->skin_mat_offsets);  gw->skin_mat_offsets = NULL; }
    if (gw->skin_mat_counts)   { RwFree(gw->skin_mat_counts);   gw->skin_mat_counts = NULL; }
    if (gw->skin_hw_verts)     { RwFree(gw->skin_hw_verts);     gw->skin_hw_verts = NULL; }
    gw->skin_hw_batch_count = 0;
    gw->skin_hw_used_mask = 0;
    if (gw->skin_rigid_verts)  { RwFree(gw->skin_rigid_verts);  gw->skin_rigid_verts = NULL; }
    if (gw->skin_blend_verts)  { RwFree(gw->skin_blend_verts);  gw->skin_blend_verts = NULL; }
    if (gw->skin_bone_starts)  { RwFree(gw->skin_bone_starts);  gw->skin_bone_starts = NULL; }
    if (gw->skin_split_batches){ RwFree(gw->skin_split_batches);gw->skin_split_batches = NULL; }
    if (gw->skin_split_indices){ RwFree(gw->skin_split_indices);gw->skin_split_indices = NULL; }
    gw->skin_split_batch_count = 0;
    gw->skin_rigid_count = 0;
    gw->skin_blend_count = 0;
    gw->skin_hw_bones = 0;
    gw->skin_mat_num = 0;
    gw->skin_cache_ready = 0;
    if (s_skin_vcache_gw == gw)
    {
        s_skin_vcache_frame = 0xFFFFFFFFu;
        s_skin_vcache_ptr = NULL;
    }
    if (s_skin_cpu_vcache_gw == gw)
    {
        s_skin_cpu_vcache_frame = 0xFFFFFFFFu;
        s_skin_cpu_vcache_gw = NULL;
    }
}

__attribute__((optimize("Os")))
void psp_gu_shutdown(void)
{
    if (!s_gu_initialized) return;
    platform_register_ge_suspend_hook(NULL);
    if (s_gu_list_open)
    {
        sceGuFinish();
        sceGuSync(GU_SYNC_FINISH, GU_SYNC_WHAT_DONE);
        s_gu_list_open = false;
    }
    sync_async_ge_early();
    s_gu_power_quiesced = 1;
    platform_log("AsyncPresent: enabled=%d presents=%u early_ge_syncs=%u power_quiesces=%u",
                 s_async_present.enabled ? 1 : 0,
                 (unsigned)s_async_present.async_presents,
                 (unsigned)s_async_present.early_ge_syncs,
                 (unsigned)s_gu_suspend_quiesces);
    if (s_triple_buffer.enabled)
    {
        platform_log("TripleBuffer: enabled=1 no_wait_swaps=%u vblank_waits=%u vram_tex=%uKiB",
                     (unsigned)s_triple_buffer.no_wait_swaps,
                     (unsigned)s_triple_buffer.vblank_waits,
                     (unsigned)(s_vram_tex_budget / 1024U));
    }
    s_async_present.reset(s_async_present_config);
    s_triple_buffer.reset(s_triple_buffer_config, 0u);
    psp_ge_submit_report();
    platform_log("WorldStrip: enabled=%u builds=%u live=%u peak=%u budget=%u draws=%llu list_refs=%llu strip_refs=%llu world_list_refs=%llu world_actual_refs=%llu",
        s_ordered_strips_enabled, s_strip_builds, s_strip_live, s_strip_peak, kOrderedStripBudget,
        (unsigned long long)s_strip_draws, (unsigned long long)s_strip_list_refs, (unsigned long long)s_strip_refs,
        (unsigned long long)s_world_list_refs, (unsigned long long)s_world_actual_refs);
    platform_log("VramCache: total hits=%llu misses=%llu evicts=%llu used=%u/%uKiB peak=%uKiB main_ram_draws=%llu oversized=%llu",
        (unsigned long long)s_vram_total_hits, (unsigned long long)s_vram_total_misses,
        (unsigned long long)s_vram_cache.evictions,
        (unsigned)(s_vram_cache.used_bytes / 1024u), (unsigned)(s_vram_cache.budget / 1024u),
        (unsigned)(s_vram_cache.peak_used_bytes / 1024u),
        (unsigned long long)s_vram_total_main_ram_draws,
        (unsigned long long)s_vram_total_oversized);
    {
        PspEdramStats est = {};
        psp_edram_get_stats(&est);
        platform_log("Edram: shutdown active=%uKiB(4m=%u) verify=%u reinit=%u/%u reason=%s",
                     (unsigned)(est.active_size / 1024u), (unsigned)est.active_4m,
                     (unsigned)est.verify_checks, (unsigned)est.reinit_ok,
                     (unsigned)est.reinit_fail, est.reason ? est.reason : "?");
    }
    s_vram_cache.invalidate_all();
    s_in_frame = false;
    sceGuDisplay(GU_FALSE);
    sceGuTerm();

    if (s_clip_buf) { if (s_clip_buf_owned) platform_free(s_clip_buf); s_clip_buf = NULL; }
    if (s_skin_buf) { platform_free(s_skin_buf); s_skin_buf = NULL; }
    if (s_im_buf)   { if (s_im_buf_owned) platform_free(s_im_buf); s_im_buf = NULL; }
    s_clip_buf_owned = false;
    s_im_buf_owned = false;
    s_clip_buf_uncached = false;
    if (s_gu_list_fallback) { free(s_gu_list_fallback); s_gu_list_fallback = NULL; }
    memset(s_bone_lru, 0, sizeof(s_bone_lru));
    s_gu_list_ptr = NULL;
    s_gu_list_bytes = 0u;
    s_rtt_offset = RTT_OFFSET;
    if (s_vfpu_ctx) { pspvfpu_deletecontext(s_vfpu_ctx); s_vfpu_ctx = NULL; }
    s_gu_initialized = false;
    s_rebegin_valid = false;
    s_active_cam = NULL;
    s_rtt_raster = NULL;
    s_camera_textures = 0;
    s_screen_draw_buffer = NULL;
    s_bound_raster = NULL;
    s_bound_filter_addr = 0xFFFFFFFFu;
    s_bound_palette = NULL;
    s_tex_enabled = false;
    clear_pending_rs_raster();
    s_model_state = PSP_MODEL_CUSTOM;
    s_cull_mode = -1;
    invalidate_gu_bone_slots();
    reset_gu_state_cache();
    platform_log("psp_gu_shutdown: GU terminated (total_frames=%u bad_mats=%u)",
                 (unsigned)s_total_frames, (unsigned)s_bad_ge_matrices);
    if (s_ambient_pose_cache.draws || s_ambient_pose_cache.bakes)
    {
        platform_log("AmbientPose: arch=%u draws=%u bakes=%u",
                     (unsigned)s_ambient_pose_cache.arch_count,
                     (unsigned)s_ambient_pose_cache.draws,
                     (unsigned)s_ambient_pose_cache.bakes);
    }
    s_ambient_pose_cache.release_all(platform_free);
    psp_gu_pause_cache_release();
}

int psp_gu_is_active(void)
{
    return s_gu_initialized ? 1 : 0;
}

void psp_gu_get_frame_stats(PspGuFrameStats* out)
{
    if (!out) return;
    *out = s_last_stats;
    out->frames = s_total_frames;
}

void psp_gu_set_render_profile(int enabled)
{
    s_render_profile = enabled != 0;
}

void psp_gu_set_perf_sample(int enabled)
{
    s_perf_sample = enabled != 0;
}

void psp_gu_set_mipmap_mode(int mode)
{
    s_mipmap_mode = (int)psp_sanitize_mipmap_mode(mode);
    s_bound_filter_valid = false;
}

void psp_gu_set_vram_mips_enabled(int enabled)
{
    s_vram_mips_enabled = enabled != 0;
}

void psp_gu_set_async_present(int enabled)
{
    s_async_present_config = enabled != 0;
    if (!s_gu_initialized)
    {
        s_async_present.reset(s_async_present_config);
    }
    else
    {
        finish_async_present_if_pending();
        s_async_present.enabled = s_async_present_config;
    }
}

void psp_gu_set_triple_buffer(int enabled)
{
    if (!s_gu_initialized)
    {
        s_triple_buffer_config = enabled != 0;
    }
}

void psp_gu_set_fps_cap(int fps_cap)
{
    s_fps_cap_min_vblanks = (fps_cap > 0 && fps_cap <= 30) ? 2u : 1u;
}

void psp_gu_sync_pending(void)
{
    sync_async_ge_early();
}

void psp_gu_finish_present(void)
{
    finish_async_present_if_pending();
}

void psp_gu_set_skin_submit(int enabled)
{
    s_skin_submit_optimized = enabled != 0;
}

void psp_gu_set_skin_w8(int enabled)
{
    s_skin_w8_enabled = enabled != 0;
}

void psp_gu_static_world_begin(void)
{
    s_static_world_scope = true;
}

void psp_gu_static_world_end(void)
{
    s_static_world_scope = false;
    psp_ge_submit_kick_now();
}

void psp_gu_set_kitchen_portals(int enabled)
{
    s_kitchen_portals_enabled = enabled != 0;
}

void psp_gu_set_indexed_sprites(int enabled)
{
    s_indexed_sprites_enabled = enabled != 0;
}

void psp_gu_kitchen_portals_begin(const char* scene, int eligible)
{
    s_kitchen_portals.active = false;
    s_hb03_portals.end();
    if (!s_kitchen_portals_enabled || !eligible || !gu_is_main_cam_active() ||
        s_rtt_raster || psp_cutscene_is_active() || !scene)
        return;

    if (strcmp(scene, "HB02") == 0)
    {
        const float near_reach = s_active_near_z *
            sqrtf(1.0f + 1.1025f * (s_cam_tan_x * s_cam_tan_x + s_cam_tan_y * s_cam_tan_y));
        s_kitchen_portals.begin(s_cam_pos.x, s_cam_pos.y, s_cam_pos.z, near_reach);
        if (s_kitchen_portals.active)
            s_cur_stats.kitchen_portals_active = 1;
    }
    else if (strcmp(scene, "HB03") == 0)
    {
        if (s_hb03_portals.begin(scene, s_cam_pos.x, s_cam_pos.y, s_cam_pos.z, true, true))
            s_cur_stats.kitchen_portals_active = 1;
    }
}

void psp_gu_kitchen_portals_end(void)
{
    s_kitchen_portals.active = false;
    s_hb03_portals.end();
}

bool psp_gu_kitchen_portals_active(void)
{
    return s_kitchen_portals.active || s_hb03_portals.active;
}

bool psp_gu_kitchen_portal_occludes(const RwSphere& sphere)
{
    if (!(sphere.radius > 0.0f)) return false;
    if (s_kitchen_portals.active &&
        s_kitchen_portals.occludes(sphere.center.x, sphere.center.y, sphere.center.z,
                                   NULL, sphere.radius))
    {
        ++s_cur_stats.kitchen_portal_atomics;
        return true;
    }
    if (s_hb03_portals.active &&
        s_hb03_portals.occludes_sphere(sphere.center.x, sphere.center.y, sphere.center.z,
                                       sphere.radius))
    {
        ++s_cur_stats.kitchen_portal_atomics;
        return true;
    }
    return false;
}

float psp_gu_active_near_z(void)
{
    return s_gu_initialized ? s_active_near_z : 0.35f;
}

float psp_gu_active_draw_distance_radial(void)
{
    return s_draw_distance.active ? PspDrawDistance::radial_cull_radius(s_draw_distance.far_z) : 0.0f;
}

void psp_gu_set_draw_distance_range(float min_distance, float max_distance)
{
    s_adaptive_distance.configure(min_distance, max_distance);
    s_draw_distance.configured = s_adaptive_distance.current;
}

void psp_gu_update_adaptive_draw_distance(uint32_t frame_work_us)
{
    psp_ge_submit_update_adaptive(frame_work_us);
    if (!s_adaptive_distance.is_adaptive()) return;
    s_draw_distance.configured = s_adaptive_distance.update(frame_work_us);
}

void psp_gu_set_occluder_cull(int enabled)
{
    s_occluder_cull.enabled = enabled != 0;
    if (!s_occluder_cull.enabled) s_occluder_cull.end();
}

void psp_gu_occluder_cull_begin(const char* scene, int eligible)
{
    if (s_occluder_cull.active_count > 0 || !gu_is_main_cam_active()) return;
    unsigned int active = s_occluder_cull.begin(
        scene, s_cam_pos.x, s_cam_pos.y, s_cam_pos.z,
        s_cam_at.x, s_cam_at.y, s_cam_at.z,
        s_active_near_z, eligible != 0, !s_rtt_raster,
        psp_cutscene_is_active() != 0, s_room_cull.active);
    if (active > 0)
    {
        s_cur_stats.occluder_active = active;
        bump_cull_epoch();
    }
}

void psp_gu_occluder_cull_end(void)
{
    if (s_occluder_cull.active_count == 0) return;
    s_occluder_cull.end();
    bump_cull_epoch();
}

uint32_t psp_gu_get_cull_epoch(void)
{
    return s_cull_epoch;
}

void psp_gu_set_room_cull(int enabled)
{
    s_room_cull.enabled = enabled != 0;
    if (!s_room_cull.enabled) { s_room_cull.end(); bump_cull_epoch(); }
}

void psp_gu_room_cull_begin(const char* scene, int eligible)
{
    if (s_room_cull.active || !gu_is_main_cam_active()) return;
    if (s_room_cull.begin(scene, s_cam_pos.x, s_cam_pos.y, s_cam_pos.z,
                          eligible != 0, !s_rtt_raster, psp_cutscene_is_active() != 0))
    {
        s_cur_stats.room_zone = s_room_cull.zone_index + 1;
        bump_cull_epoch();
    }
}

void psp_gu_room_cull_end(void)
{
    if (!s_room_cull.active) return;
    s_room_cull.end();
    bump_cull_epoch();
}

void psp_gu_set_draw_distance(float distance)
{
    s_draw_distance.configured =
        (distance >= PSP_DRAW_DISTANCE_MIN && distance <= PSP_DRAW_DISTANCE_MAX) ? distance : 0.0f;
}

void psp_gu_set_scene_draw_floor(float floor_distance)
{
    s_draw_distance.scene_floor =
        (floor_distance >= 40.0f && floor_distance <= PSP_DRAW_DISTANCE_SCENE_MAX) ? floor_distance : 0.0f;
}

void psp_gu_set_scene_draw_default_cap(float cap_distance)
{
    s_draw_distance.scene_default_cap =
        (cap_distance >= 40.0f && cap_distance <= PSP_DRAW_DISTANCE_SCENE_MAX) ? cap_distance : 0.0f;
}

void psp_gu_set_scene_slide_mode(int is_slide_scene)
{
    s_scene_slide_mode = (is_slide_scene != 0);
}

void psp_gu_set_distance_full_bg(int full_bg)
{
    s_distance_full_bg = (full_bg != 0);
}

void psp_gu_world_distance_begin(int eligible, uint32_t fog_argb)
{
    if (gu_is_main_cam_active())
    {
        s_anim_lod.update_camera(s_clip_planes, s_cam_pos.x, s_cam_pos.y, s_cam_pos.z,
                                 s_total_frames,
                                 eligible != 0 && !s_rtt_raster && s_clip_planes_valid &&
                                 psp_cutscene_is_active() == 0,
                                 s_last_stats.skinned_draws >= 12u);
    }
    if (s_draw_distance.active || !gu_is_main_cam_active()) return;
    const float original_far = s_active_cam->farPlane > s_active_near_z + 1.0f ? s_active_cam->farPlane : 400.0f;
    if (!s_draw_distance.begin(original_far, eligible != 0, !s_rtt_raster, psp_cutscene_is_active() != 0)) return;
    s_distance_fog_argb = (fog_argb & 0xFF000000u) ? fog_argb :
        ((fog_argb & 0xFFFFFFu) ? (0xFF000000u | fog_argb) : 0xFF75B9CCu);
    s_distance_fog_suppressed = false;
    s_cur_stats.draw_distance = s_draw_distance.far_z;
    draw_distance_horizon_fog();
    set_world_projection(PspDrawDistance::cull_far(s_draw_distance.far_z, s_cam_at.y, original_far),
                         PspDrawDistance::projection_far(s_draw_distance.far_z, original_far));
    invalidate_fog_hw_cache();
    apply_fog_state();
    bump_cull_epoch();
}

void psp_gu_world_distance_end(void)
{
    if (!s_draw_distance.active) return;
    s_draw_distance.end();
    s_distance_fog_suppressed = false;
    bump_cull_epoch();
    if (!s_active_cam) return;
    const float original_far = s_active_cam->farPlane > s_active_near_z + 1.0f ? s_active_cam->farPlane : 400.0f;
    set_world_projection(original_far, original_far);
    invalidate_fog_hw_cache();
    apply_fog_state();
}

void psp_gu_sky_projection(bool extend)
{
    if (!gu_is_main_cam_active() || s_rtt_raster) return;
    const float scene_far = s_active_cam->farPlane > s_active_near_z + 1.0f ?
        s_active_cam->farPlane : 400.0f;
    // GL03 scales its background dome to a radius of about 400 world units.
    // Fog limits the ordinary camera to 285, while the sky has fog and Z writes off.
    if (scene_far >= 512.0f) return;
    const float sky_far = extend ? 512.0f : scene_far;
    set_world_projection(sky_far, sky_far);
    bump_cull_epoch();
}


// ============================================================================
// Render states
// ============================================================================
RwBool psp_gu_render_state_set(RwRenderState state, void* value)
{
    if (!gu_is_main_cam_active())
    {
        if (!s_in_frame && (unsigned)state < 64U) s_render_states[(unsigned)state] = value;
        return TRUE;
    }
    if ((unsigned)state < 64U)
    {
        s_render_states[(unsigned)state] = value;
    }

    switch (state)
    {
    case rwRENDERSTATETEXTURERASTER:
        // Defer GE texture binding until the next Im2D/Im3D draw. This avoids redundant
        // 3D-texture rebinds + sceGuTexFlush on xFont::restore_render_state() while keeping
        // RwRenderStateGet and all 2D/3D draws 100% semantically identical.
        s_pending_rs_raster = (RwRaster*)value;
        s_pending_rs_filter_addr = 0x00001102u;
        s_rs_raster_dirty = true;
        break;
    case rwRENDERSTATEZTESTENABLE:
    case rwRENDERSTATEZWRITEENABLE:
        apply_gu_depth_state();
        break;
    case rwRENDERSTATECULLMODE:
    {
        RwCullMode cm = (RwCullMode)(uintptr_t)value;
        if (cm == rwCULLMODECULLBACK)
        {
            if (s_cull_mode != 1)
            {
                sceGuFrontFace(GU_CCW);
                sceGuEnable(GU_CULL_FACE);
                s_cull_mode = 1;
            }
        }
        else if (cm == rwCULLMODECULLFRONT)
        {
            if (s_cull_mode != 2)
            {
                sceGuFrontFace(GU_CW);
                sceGuEnable(GU_CULL_FACE);
                s_cull_mode = 2;
            }
        }
        else
        {
            if (s_cull_mode != 0)
            {
                sceGuDisable(GU_CULL_FACE);
                s_cull_mode = 0;
            }
        }
        break;
    }
    case rwRENDERSTATEVERTEXALPHAENABLE:
    case rwRENDERSTATESRCBLEND:
    case rwRENDERSTATEDESTBLEND:
        apply_blend_state();
        break;
    case rwRENDERSTATESHADEMODE:
    {
        const int flat = ((RwShadeMode)(uintptr_t)value == rwSHADEMODEFLAT) ? 1 : 0;
        if (s_gu_shade_state != flat)
        {
            sceGuShadeModel(flat ? GU_FLAT : GU_SMOOTH);
            s_gu_shade_state = flat;
        }
        break;
    }
    case rwRENDERSTATETEXTUREADDRESS:
    {
        RwTextureAddressMode am = (RwTextureAddressMode)(uintptr_t)value;
        const uint32_t addr_bits = (am == rwTEXTUREADDRESSCLAMP) ? 0x00003302u : 0x00001102u;
        if (s_rs_raster_dirty)
        {
            s_pending_rs_filter_addr = addr_bits;
        }
        else
        {
            int mode = (am == rwTEXTUREADDRESSCLAMP) ? GU_CLAMP : GU_REPEAT;
            const int wrap_key = (mode << 1) | mode;
            if (wrap_key != s_gu_tex_wrap_key)
            {
                sceGuTexWrap(mode, mode);
                s_gu_tex_wrap_key = wrap_key;
            }
            s_bound_filter_addr = addr_bits;
        }
        break;
    }
    case rwRENDERSTATETEXTUREFILTER:
    {
        RwTextureFilterMode fm = (RwTextureFilterMode)(uintptr_t)value;
        int f = (fm == rwFILTERNEAREST) ? GU_NEAREST : GU_LINEAR;
        if (s_gu_tex_filter_min != f || s_gu_tex_filter_mag != f)
        {
            sceGuTexFilter(f, f);
            s_gu_tex_filter_min = f;
            s_gu_tex_filter_mag = f;
            s_bound_filter_valid = false;
        }
        break;
    }
    case rwRENDERSTATEFOGENABLE:
        if (s_draw_distance.active) s_distance_fog_suppressed = (value == NULL);
        apply_fog_state();
        break;
    case rwRENDERSTATEFOGCOLOR:
    {
        apply_fog_state();
        break;
    }
    default:
        break;
    }
    return TRUE;
}

RwBool psp_gu_render_state_get(RwRenderState state, void* value)
{
    if (value)
    {
        if (state == rwRENDERSTATETEXTURERASTER && gu_is_main_cam_active())
        {
            *(void**)value = s_rs_raster_dirty ? (void*)s_pending_rs_raster
                                               : (s_tex_enabled ? (void*)s_bound_raster : NULL);
        }
        else
        {
            *(void**)value = ((unsigned)state < 64U) ? s_render_states[(unsigned)state] : NULL;
        }
    }
    return TRUE;
}

unsigned int psp_gu_shadow_depth_offset(unsigned int offset)
{
    unsigned int previous = s_depth_offset;
    if (gu_is_main_cam_active() && offset != previous)
    {
        s_depth_offset = offset;
        sceGuDepthOffset(offset);
    }
    return previous;
}

// ============================================================================
// Camera lifecycle
// ============================================================================
RwCamera* RwCameraClear(RwCamera* camera, RwRGBA* colour, RwInt32 clearMode)
{
    if (is_screen_camera(camera))
    {
        s_pending_clear_flags |= (uint32_t)clearMode;
        if (colour)
        {
            s_pending_clear_color = (uint32_t)colour->red |
                                    ((uint32_t)colour->green << 8) |
                                    ((uint32_t)colour->blue << 16) |
                                    ((uint32_t)colour->alpha << 24);
        }
    }
    else if (is_texture_camera(camera))
    {
        PspRasterWrap* rw = (PspRasterWrap*)camera->frameBuffer;
        rw->clear_flags |= (uint32_t)clearMode;
        if (colour) rw->clear_color = (uint32_t)colour->red |
            ((uint32_t)colour->green << 8) | ((uint32_t)colour->blue << 16) |
            ((uint32_t)colour->alpha << 24);
    }
    return camera;
}

RwCamera* psp_gu_camera_begin_update(RwCamera* cam)
{
    RwEngineInstance->curCamera = cam;
    if (!cam) return NULL;

    // Update camera viewMatrix and frustum planes even for non-screen cameras
    RwFrame* frame = (RwFrame*)cam->object.object.parent;
    RwMatrix cam_ltm;
    if (frame)
    {
        // television::move writes the modelling basis directly after translating
        // its frame. Synchronize it before reading the camera's world transform.
        cam_ltm = *RwFrameGetLTM(frame);
    }
    else
    {
        set_identity_rwmat(&cam_ltm);
    }
    float tan_y = (cam->viewWindow.y > 0.01f) ? cam->viewWindow.y : 0.577f;
    // Allocate only cameras actually rendered (the unused ShadowCamera stays
    // a lightweight placeholder). Failed/unsupported targets keep the skip path.
    const bool rtt = is_texture_camera(cam) && psp_rw_camera_texture_prepare(cam->frameBuffer);
    float aspect = rtt ? cam->viewWindow.x / tan_y : (float)PSP_SCR_WIDTH / (float)PSP_SCR_HEIGHT;
    float tan_x = tan_y * aspect;

    if (!is_screen_camera(cam) && !rtt)
    {
        RwMatrixInvert(&cam->viewMatrix, &cam_ltm);
        ++s_offscreen_cam_depth;
        return cam;
    }

    if (!s_gu_initialized)
    {
        psp_gu_init();
    }

    if (platform_power_suspended())
    {
        quiesce_gu_if_power_suspended();
    }

    // Complete deferred frame N sync + VBlank + swap before starting frame N+1 (or RTT pass).
    finish_async_present_if_pending();

    if (rtt && s_gu_list_open)
    {
        // The caller ends its screen pass before updating the television. Finish
        // it before reusing scratch vertices, without swapping the display.
        sceGuFinish();
        sceGuSync(GU_SYNC_FINISH, GU_SYNC_WHAT_DONE);
        s_vram_cache.on_ge_sync();
        s_gu_list_open = false;
        s_rebegin_valid = false;
    }

    // Fast path for mid-frame Z-clear (e.g. zSceneRenderPostFX before HUD/UI):
    // reuse the open GE display list, viewMatrix, frustum planes, projection,
    // and bound texture/palette caches when the screen camera did not move.
    if (s_gu_list_open && !rtt && s_rebegin_valid && cam == s_rebegin_cam && s_clip_planes_valid)
    {
        const float fast_far_z = cam->farPlane > s_active_near_z + 1.0f ? cam->farPlane : 400.0f;
        if (s_active_near_z == s_rebegin_near_z && fast_far_z == s_rebegin_far_z &&
            tan_x == s_rebegin_tan_x && tan_y == s_rebegin_tan_y &&
            memcmp(&cam_ltm, &s_rebegin_ltm, sizeof(RwMatrix)) == 0)
        {
            s_rtt_raster = NULL;
            s_target_width = PSP_SCR_WIDTH;
            s_target_height = PSP_SCR_HEIGHT;
            s_cam_width = (cam->frameBuffer->width > 0) ? (float)cam->frameBuffer->width : 640.0f;
            s_cam_height = (cam->frameBuffer->height > 0) ? (float)cam->frameBuffer->height : 480.0f;
            s_active_cam = cam;
            s_in_frame = true;

            if (s_tex_enabled)
            {
                sceGuDisable(GU_TEXTURE_2D);
                s_tex_enabled = false;
            }
            clear_pending_rs_raster();
            if (s_gu_depth_mode != PSP_GU_DEPTH_TEST_WRITE)
            {
                sceGuDepthFunc(GU_GEQUAL);
                sceGuEnable(GU_DEPTH_TEST);
                sceGuDepthMask(GU_FALSE);
                s_gu_depth_mode = PSP_GU_DEPTH_TEST_WRITE;
            }
            if (s_gu_pixel_mask != 0u)
            {
                sceGuPixelMask(0u);
                s_gu_pixel_mask = 0u;
            }
            if (s_cull_mode != 0)
            {
                sceGuDisable(GU_CULL_FACE);
                s_cull_mode = 0;
            }
            if (s_hw_mod_enabled)
            {
                sceGuDisable(GU_LIGHTING);
                s_hw_mod_enabled = false;
            }
            const uint32_t def_blend = (uint32_t)GU_SRC_ALPHA | (((uint32_t)GU_ONE_MINUS_SRC_ALPHA) << 8);
            if (!s_gu_blend_valid || !s_gu_blend_enabled || s_gu_blend_key != def_blend)
            {
                sceGuEnable(GU_BLEND);
                sceGuBlendFunc(GU_ADD, GU_SRC_ALPHA, GU_ONE_MINUS_SRC_ALPHA, 0, 0);
                s_gu_blend_valid = true;
                s_gu_blend_enabled = true;
                s_gu_blend_key = def_blend;
                sync_fog_for_blend(false);
            }
            apply_gu_dither_state(true);

            int gu_clear = 0;
            if ((s_pending_clear_flags & rwCAMERACLEARIMAGE) || !s_frame_color_cleared)
            {
                sceGuClearColor(s_pending_clear_color);
                gu_clear |= GU_COLOR_BUFFER_BIT;
                s_frame_color_cleared = true;
            }
            if ((s_pending_clear_flags & rwCAMERACLEARZ) || (gu_clear & GU_COLOR_BUFFER_BIT))
            {
                sceGuClearDepth(0);
                gu_clear |= GU_DEPTH_BUFFER_BIT;
            }
            if (gu_clear != 0)
            {
                sceGuClear(gu_clear);
            }
            s_pending_clear_flags = 0;
            s_gu_tex_q16_active = false;
            reapply_uv_xform_hw();
            ensure_cam_origin_model();
            return cam;
        }
    }

    RwMatrixInvert(&cam->viewMatrix, &cam_ltm);
    s_rtt_raster = rtt ? cam->frameBuffer : NULL;
    s_target_width = rtt ? cam->frameBuffer->width : PSP_SCR_WIDTH;
    s_target_height = rtt ? cam->frameBuffer->height : PSP_SCR_HEIGHT;

    s_cam_width = (cam->frameBuffer->width > 0) ? (float)cam->frameBuffer->width : 640.0f;
    s_cam_height = (cam->frameBuffer->height > 0) ? (float)cam->frameBuffer->height : 480.0f;
    s_cam_pos = cam_ltm.pos;
    s_cam_right = cam_ltm.right;
    s_cam_up = cam_ltm.up;
    s_cam_at = cam_ltm.at;
    s_cam_tan_x = tan_x;
    s_cam_tan_y = tan_y;

    float near_z = s_active_near_z;
    if (!s_gu_list_open)
    {
        s_cached_anchor_planes_valid = false;
        if (!rtt)
        {
            psp_env_sync_world_anchor(cam_ltm.pos.x, cam_ltm.pos.y, cam_ltm.pos.z);
        }
        s_rebegin_valid = false;
        const bool in_cutscene = !rtt && (psp_cutscene_is_active() != 0);
        s_csn_active_frame = in_cutscene;
        const bool in_convers = !rtt && !in_cutscene && (psp_camera_is_convers() != 0);
        if (rtt)
        {
            near_z = cam->nearPlane > 0.05f ? cam->nearPlane : 0.05f;
            s_csn_track_z = false;
        }
        else if (in_cutscene || in_convers)
        {
            const float min_allowed = (cam->nearPlane > 0.05f) ? cam->nearPlane : 0.05f;
            const float max_allowed = in_cutscene ? 2.50f : 0.35f;
            float dpx = cam_ltm.pos.x - s_csn_prev_pos.x;
            float dpy = cam_ltm.pos.y - s_csn_prev_pos.y;
            float dpz = cam_ltm.pos.z - s_csn_prev_pos.z;
            float dp2 = dpx * dpx + dpy * dpy + dpz * dpz;
            float at_dot = cam_ltm.at.x * s_csn_prev_at.x +
                           cam_ltm.at.y * s_csn_prev_at.y +
                           cam_ltm.at.z * s_csn_prev_at.z;
            const bool cam_cut = !s_csn_prev_valid || (dp2 > 1.0f) || (at_dot < 0.92f);
            if (cam_cut)
            {
                s_csn_near_z = min_allowed;
                s_csn_frames_since_cut = 0;
            }
            else
            {
                float target = (s_csn_prev_min_z < 1e8f) ? (s_csn_prev_min_z * 0.70f) : 0.35f;
                if (target < min_allowed) target = min_allowed;
                if (target > max_allowed) target = max_allowed;
                if (target < s_csn_near_z || s_csn_frames_since_cut == 1u)
                {
                    s_csn_near_z = target;
                }
                else
                {
                    s_csn_near_z += (target - s_csn_near_z) * 0.25f;
                    if (s_csn_near_z > target) s_csn_near_z = target;
                }
            }
            s_csn_prev_pos = cam_ltm.pos;
            s_csn_prev_at = cam_ltm.at;
            s_csn_prev_valid = true;
            ++s_csn_frames_since_cut;
            s_csn_cur_min_z = 1e9f;
            s_csn_track_z = true;
            near_z = s_csn_near_z;
        }
        else
        {
            // PSP has a 16-bit depth buffer (vs 24-bit on GC/PS2). Raising near_z safely
            // from 0.35m up to 0.60m (ordinary worlds) or 0.75m (open slide courses) when
            // the camera is well behind the player gives ~1.7-2.1x finer Z resolution at
            // 20..120m while dropping back immediately to 0.35m when close to the player.
            float px = 0.0f, py = 0.0f, pz = 0.0f;
            if (psp_port_get_player_pos(&px, &py, &pz))
            {
                const float dx = cam_ltm.pos.x - px;
                const float dy = cam_ltm.pos.y - py;
                const float dz = cam_ltm.pos.z - pz;
                const float dist = sqrtf(dx * dx + dy * dy + dz * dz);
                near_z = psp_gameplay_near_z(cam->nearPlane, dist, s_scene_slide_mode);
            }
            else
            {
                near_z = cam->nearPlane > 0.35f ? cam->nearPlane : 0.35f;
            }
            s_csn_prev_valid = false;
            s_csn_near_z = near_z;
            s_csn_prev_min_z = 1e9f;
            s_csn_cur_min_z = 1e9f;
            s_csn_track_z = false;
            s_csn_frames_since_cut = 0;
        }
        s_active_near_z = near_z;
    }

    const float camera_far_z = cam->farPlane > near_z + 1.0f ? cam->farPlane : 400.0f;
    compute_rw_frustum_planes(cam, &cam_ltm, tan_x, tan_y, near_z, camera_far_z);

    if (!s_gu_list_open)
    {
        if (s_vram_reset_pending)
        {
            s_vram_cache.invalidate_all();
            s_vram_reset_pending = false;
        }
        s_vram_cache.on_ge_sync();
        const uint32_t want_budget = s_vram_tex_budget -
            ((s_camera_textures > 0 && s_edram_layout.rtt_overlaps_vram) ? (uint32_t)RTT_BYTES : 0u);
        s_vram_cache.resize_budget(want_budget);
    }

    s_active_cam = cam;
    s_in_frame = true;
    if (!s_gu_list_open)
    {
        s_clip_used = 0;
        s_im_used = 0;
        s_im3d_idx_used = 0;
        s_gu_power_quiesced = 0;
        __asm__ volatile("" ::: "memory");
        sceGuStart(GU_DIRECT, s_gu_list_ptr);
        s_gu_list_open = true;
    }
    s_bound_raster = NULL;
    s_bound_filter_addr = 0xFFFFFFFFu;
    s_bound_palette = NULL;
    s_bound_in_vram = false;
    s_tex_enabled = false;
    clear_pending_rs_raster();
    s_cull_mode = 0;
    s_model_state = PSP_MODEL_CUSTOM;
    s_bone_cache_frame = s_skin_vcache_frame = s_skin_cpu_vcache_frame = 0xFFFFFFFFu;
    invalidate_gu_bone_slots();
    reset_gu_state_cache();
    s_gu_tex_q16_active = false;
    reapply_uv_xform_hw();
    bump_cull_epoch();

    sceGuDrawBufferList(GU_PSM_5650, rtt ? (void*)(uintptr_t)s_rtt_offset : s_screen_draw_buffer,
                        rtt ? RTT_STRIDE : PSP_BUF_STRIDE);
    sceGuOffset(2048 - s_target_width / 2, 2048 - s_target_height / 2);
    sceGuViewport(2048, 2048, s_target_width, s_target_height);
    sceGuScissor(0, 0, s_target_width, s_target_height);

    sceGuDisable(GU_TEXTURE_2D);
    sceGuDepthFunc(GU_GEQUAL);
    sceGuEnable(GU_DEPTH_TEST);
    sceGuDepthMask(GU_FALSE);
    sceGuPixelMask(0u);
    s_gu_pixel_mask = 0u;
    sceGuEnable(GU_ALPHA_TEST);
    sceGuAlphaFunc(GU_GREATER, 0, 0xFF);
    sceGuEnable(GU_BLEND);
    sceGuBlendFunc(GU_ADD, GU_SRC_ALPHA, GU_ONE_MINUS_SRC_ALPHA, 0, 0);
    apply_gu_dither_state(true);
    sceGuDisable(GU_CULL_FACE);
    init_hw_modulate_state();

    int gu_clear = 0;
    if (rtt)
    {
        PspRasterWrap* rw = (PspRasterWrap*)s_rtt_raster;
        sceGuClearColor(rw->clear_color);
        sceGuClearDepth(0);
        // Always clear depth: the target shares the main screen's depth buffer.
        gu_clear = GU_DEPTH_BUFFER_BIT;
        if (rw->clear_flags & rwCAMERACLEARIMAGE) gu_clear |= GU_COLOR_BUFFER_BIT;
        rw->clear_flags = 0;
    }
    else if ((s_pending_clear_flags & rwCAMERACLEARIMAGE) || !s_frame_color_cleared)
    {
        sceGuClearColor(s_pending_clear_color);
        gu_clear |= GU_COLOR_BUFFER_BIT;
        s_frame_color_cleared = true;
    }
    if (!rtt && ((s_pending_clear_flags & rwCAMERACLEARZ) || (gu_clear & GU_COLOR_BUFFER_BIT)))
    {
        sceGuClearDepth(0);
        gu_clear |= GU_DEPTH_BUFFER_BIT;
    }
    if (gu_clear != 0)
    {
        sceGuClear(gu_clear);
    }
    if (!rtt) s_pending_clear_flags = 0;

    float far_z = cam->farPlane > near_z + 1.0f ? cam->farPlane : 400.0f;
    float fovy_deg = 114.591559f * atanf(tan_y);

    sceGumMatrixMode(GU_PROJECTION);
    sceGumLoadIdentity();
    sceGuDepthOffset(0);
    s_depth_offset = 0;
    sceGumPerspective(fovy_deg, aspect, near_z, far_z);

    ScePspFVector3 eye = { 0.0f, 0.0f, 0.0f };
    ScePspFVector3 up = { cam_ltm.up.x, cam_ltm.up.y, cam_ltm.up.z };
    ScePspFVector3 target = { cam_ltm.at.x, cam_ltm.at.y, cam_ltm.at.z };

    sceGumMatrixMode(GU_VIEW);
    sceGumLoadIdentity();
    sceGumLookAt(&eye, &target, &up);

    psp_make_world_origin_mat(s_cam_pos, s_world_model_mat);
    sceGumMatrixMode(GU_MODEL);
    sceGumLoadIdentity();
    sceGumUpdateMatrix();
    s_model_state = PSP_MODEL_CAM_ORIGIN;
    if (!rtt)
    {
        s_rebegin_valid = true;
        s_rebegin_cam = cam;
        s_rebegin_ltm = cam_ltm;
        s_rebegin_near_z = near_z;
        s_rebegin_far_z = far_z;
        s_rebegin_tan_x = tan_x;
        s_rebegin_tan_y = tan_y;
    }
    if (!rtt && psp_cutscene_is_active() != 0)
    {
        s_anim_lod.active = false;
    }

    return cam;
}

RwCamera* psp_gu_camera_end_update(RwCamera* cam)
{
    if (s_rtt_raster && cam == s_active_cam)
    {
        RwRaster* raster = s_rtt_raster;
        // Transfer exclusive ownership of the isolated cached destination to GE.
        psp_cache::GeWriteDestination target(raster->cpPixels,
            psp_cache::isolated_bytes(((PspRasterWrap*)raster)->pixel_bytes));
        sceGuCopyImage(GU_PSM_5650, 0, 0, raster->width, raster->height,
                       RTT_STRIDE, (uint8_t*)sceGeEdramGetAddr() + s_rtt_offset,
                       0, 0, raster->width, target.data());
        sceGuTexSync();
        sceGuFinish();
        target.complete();
        s_gu_list_open = false;
        s_in_frame = false;
        s_active_cam = NULL;
        s_rtt_raster = NULL;
        s_gu_pixel_mask = 0u;
        s_clip_planes_valid = false;
        s_bound_raster = NULL;
        clear_pending_rs_raster();
        RwEngineInstance->curCamera = NULL;
        return cam;
    }
    if (!is_screen_camera(cam))
    {
        if (s_offscreen_cam_depth > 0) --s_offscreen_cam_depth;
        if (s_in_frame && s_offscreen_cam_depth == 0)
        {
            RwEngineInstance->curCamera = s_active_cam;
        }
        else if (RwEngineInstance->curCamera == cam)
        {
            RwEngineInstance->curCamera = NULL;
        }
        return cam;
    }
    if (RwEngineInstance->curCamera == cam)
    {
        RwEngineInstance->curCamera = NULL;
    }
    if (s_in_frame && cam == s_active_cam)
    {
        // Stop cutscene min-Z tracking at the end of the main 3D world pass so subsequent
        // same-frame passes (3D HUD pickups/icons rendered close to the camera after Z-clear)
        // cannot collapse the cutscene near_z back down to 0.05m.
        if (s_csn_track_z)
        {
            s_csn_prev_min_z = s_csn_cur_min_z;
            s_csn_track_z = false;
        }
        s_cur_stats.near_z = s_active_near_z;
        // Defer sceGuFinish/sceGuSync until RwCameraShowRaster so mid-frame Z-clears
        // (e.g. zSceneRenderPostFX before HUD) stay inside one continuous GE command list.
        s_in_frame = false;
        s_offscreen_cam_depth = 0;
        s_active_cam = NULL;
    }
    return cam;
}

RwCamera* RwCameraBeginUpdate(RwCamera* camera)
{
    return psp_gu_camera_begin_update(camera);
}

RwCamera* RwCameraEndUpdate(RwCamera* camera)
{
    return psp_gu_camera_end_update(camera);
}

RwCamera* RwCameraShowRaster(RwCamera* camera, void*, RwUInt32)
{
    if (s_gu_initialized && is_screen_camera(camera))
    {
        const float live_dd = s_cur_stats.draw_distance;
        psp_quick_menu_on_frame_present(s_cur_stats.gpu_wait_us, live_dd, live_dd >= 39.5f ? 1 : 0);

        const bool list_was_open = s_gu_list_open;
        if (list_was_open)
        {
            if (psp_quick_menu_wants_render())
            {
                if ((unsigned)sceGuCheckList() > s_gu_list_bytes - 16384u)
                {
                    flush_gu_midframe();
                }
                sceGuDrawBufferList(GU_PSM_5650, s_screen_draw_buffer, PSP_BUF_STRIDE);
                psp_quick_menu_render_gu();
                s_bound_raster = NULL;
                s_bound_palette = NULL;
                s_tex_enabled = false;
                s_cull_mode = 0;
                s_hw_mod_enabled = false;
                s_uv_xform_active = false;
                s_gu_tex_q16_active = false;
                s_fog_additive_active = false;
                reset_gu_state_cache();
            }
            sceGuFinish();
            s_gu_list_open = false;
        }
        s_rebegin_valid = false;
        if (platform_power_suspended())
        {
            if (list_was_open)
            {
                PspAsyncGeSyncFn()();
            }
            quiesce_gu_if_power_suspended();
        }
        else
        {
            s_async_present.on_show_raster(list_was_open, PspAsyncGeSyncFn(), PspAsyncSwapFn());
            if (!s_async_present.ge_pending)
            {
                __asm__ volatile("" ::: "memory");
                s_gu_power_quiesced = 1;
            }
        }
        if (s_csn_track_z)
        {
            s_csn_prev_min_z = s_csn_cur_min_z;
            s_csn_track_z = false;
        }
        s_cur_stats.vram_hits = (uint32_t)s_vram_total_hits;
        s_cur_stats.vram_misses = (uint32_t)s_vram_total_misses;
        s_cur_stats.vram_evicts = (uint32_t)s_vram_cache.evictions;
        s_cur_stats.vram_bytes = s_vram_cache.used_bytes;
        s_cur_stats.vram_peak_bytes = s_vram_cache.peak_used_bytes;
        s_cur_stats.vram_budget_bytes = s_vram_cache.budget;
        s_cur_stats.vram_avoided_searches = (uint32_t)s_vram_cache.avoided_searches;
        s_cur_stats.vram_main_ram_draws = (uint32_t)s_vram_total_main_ram_draws;
        s_cur_stats.vram_oversized = (uint32_t)s_vram_total_oversized;
        s_cur_stats.skin_profile.sampled = s_render_profile && s_total_frames % 30u == 0;
        s_last_stats = s_cur_stats;
        memset(&s_cur_stats, 0, sizeof(s_cur_stats));
        s_anim_lod.end_frame();
        ++s_total_frames;
    }
    return camera;
}

static const int kFrustumTestOrder[] = { 1, 2, 4, 3, 5, 0 };

RwFrustumTestResult psp_gu_env_group_visibility(const RwCamera* camera, const RwSphere& sphere, unsigned count)
{
    if (camera != s_active_cam || sphere.radius <= 0.0f) return rwSPHEREBOUNDARY;
    ++s_cur_stats.env_group_tests;
    bool partial = false;
    if (s_draw_distance.active)
    {
        if (s_draw_distance.sphere_outside_radial(
                s_cam_pos.x, s_cam_pos.y, s_cam_pos.z,
                sphere.center.x, sphere.center.y, sphere.center.z, sphere.radius))
        {
            s_cur_stats.env_group_culled_atomics += count;
            return rwSPHEREOUTSIDE;
        }
        if (!s_draw_distance.sphere_inside_radial(
                s_cam_pos.x, s_cam_pos.y, s_cam_pos.z,
                sphere.center.x, sphere.center.y, sphere.center.z, sphere.radius))
        {
            partial = true;
        }
    }
    for (unsigned i = 0; i < sizeof(kFrustumTestOrder) / sizeof(kFrustumTestOrder[0]); ++i)
    {
        const RwPlane& p = camera->frustumPlanes[kFrustumTestOrder[i]].plane;
        const float distance = p.normal.x * sphere.center.x + p.normal.y * sphere.center.y +
                               p.normal.z * sphere.center.z - p.distance;
        if (distance > sphere.radius)
        {
            s_cur_stats.env_group_culled_atomics += count;
            return rwSPHEREOUTSIDE;
        }
        if (distance > -sphere.radius) partial = true;
    }
    if (partial) return rwSPHEREBOUNDARY;
    s_cur_stats.env_group_inside_atomics += count;
    return rwSPHEREINSIDE;
}

extern "C" void psp_port_count_early_prop_lod(void)
{
    ++s_cur_stats.early_prop_lods;
}

extern "C" void psp_port_count_pickup_cull(void)
{
    ++s_cur_stats.pickup_culls;
}

void psp_gu_set_anim_lod_distant(int allow)
{
    s_anim_lod_allow_distant = (allow != 0);
}

extern "C" int psp_port_defer_model_eval(const void* model_ptr, float x, float y, float z,
                                         float radius, unsigned int entity_id)
{
    const int mode = s_anim_lod.should_skip_eval_mode(model_ptr, x, y, z, radius, entity_id,
                                                      s_anim_lod_allow_distant);
    if (mode != 0)
    {
        ++s_cur_stats.anim_eval_skips;
    }
    return mode;
}

extern "C" void psp_port_mark_deferred_eval(const void* model_ptr)
{
    if (model_ptr) s_anim_lod.mark_deferred(model_ptr);
}

extern "C" int psp_port_consume_deferred_eval(const void* model_ptr)
{
    return s_anim_lod.consume_deferred(model_ptr) ? 1 : 0;
}

extern "C" void psp_port_note_anim_skip_hier(const void* hier_mats)
{
    s_anim_lod.mark_skipped_hier(hier_mats);
}

extern "C" void psp_port_note_anim_throttle_hier(const void* hier_mats)
{
    if (s_anim_lod.last_eval_throttled)
    {
        s_anim_lod.mark_throttled_hier(hier_mats);
    }
}

extern "C" int psp_gu_is_crowd_mode(void)
{
    return s_anim_lod.crowd_mode ? 1 : 0;
}

extern "C" int psp_gu_atomic_is_skinned(const void* atomic_ptr)
{
    const RpAtomic* atomic = (const RpAtomic*)atomic_ptr;
    return (atomic && atomic->geometry && RpSkinGeometryGetSkin(atomic->geometry) != NULL) ? 1 : 0;
}

extern "C" int psp_port_npc_update_mode(float nx, float ny, float nz, float radius,
                                        float px, float py, float pz,
                                        unsigned int entity_id, unsigned int num_updates,
                                        int is_culled, float elapsed_sec)
{
    // Keep distant/off-screen 1/2-rate throttling active down to 20 FPS (50 ms)
    // to prevent a cliff right at 33.3 ms where disabling throttling for 120..170 distant
    // NPCs causes +5..7 ms uloop spikes and traps BB01/RB01 at 37..42 ms. Max ndt stays
    // capped at 0.06666667s; nearby (<30m), visible (<46m), falling, boss, and fly-in NPCs
    // always run 1:1.
    if (elapsed_sec > 0.050f || zcam_fly != 0) return 0;
    const bool allow = s_anim_lod.active;
    const bool allow_quad = (elapsed_sec <= 0.01666667f);
    return psp_npc_update_mode(nx, ny, nz, radius, px, py, pz,
                               s_anim_lod.cam_x, s_anim_lod.cam_y, s_anim_lod.cam_z,
                               s_anim_lod.px, s_anim_lod.py, s_anim_lod.pz, s_anim_lod.pd,
                               allow, s_anim_lod.frame_num, entity_id, num_updates,
                               is_culled != 0, allow, allow_quad);
}

extern "C" int psp_port_skip_subpixel_prop(float x, float y, float z, float radius, int was_hidden)
{
    if (!gu_is_main_cam_active() || s_rtt_raster) return 0;
    x -= s_cam_pos.x;
    y -= s_cam_pos.y;
    z -= s_cam_pos.z;
    const float cx = x * s_cam_right.x + y * s_cam_right.y + z * s_cam_right.z;
    const float cy = x * s_cam_up.x + y * s_cam_up.y + z * s_cam_up.z;
    const float cz = x * s_cam_at.x + y * s_cam_at.y + z * s_cam_at.z;
    if (!psp_prop_subpixel(fabsf(cx), fabsf(cy), cz, radius, s_cam_tan_x, s_cam_tan_y, was_hidden != 0))
        return 0;
    ++s_cur_stats.subpixel_props;
    return 1;
}

void psp_gu_set_vram_retry_cache(bool enabled)
{
    s_vram_retry_cache = enabled;
}

void psp_gu_profile_vram_bypass(bool bypass)
{
    s_profile_vram_bypass = bypass;
}

void psp_gu_profile_alpha_bucket(bool end)
{
    s_cur_stats.alpha_bucket_draws = end ?
        s_cur_stats.draws - s_cur_stats.alpha_bucket_draws : s_cur_stats.draws;
}

static __attribute__((optimize("Os"))) bool is_opaque_rigid_prop(const RpAtomic* atomic)
{
    if (!atomic || !atomic->geometry || (atomic->renderCallBack &&
        atomic->renderCallBack != AtomicDefaultRenderCallBack))
        return false;
    const RpGeometry& geom = *atomic->geometry;
    if (((const PspGeometryWrap*)&geom)->skin || geom.numTriangles <= 0 ||
        geom.numMorphTargets != 1 || !geom.matList.materials)
        return false;
    for (RwInt32 i = 0; i < geom.matList.numMaterials; ++i)
    {
        const RpMaterial* mat = geom.matList.materials[i];
        // Allow alpha-cutout foliage/props in the opaque bucket (!(PipeFlags & 0xFF00));
        // genuinely translucent materials have mat->color.alpha < 255 or vertex alpha < 255.
        if (!mat || mat->color.alpha != 255 ||
            (mat->texture && !mat->texture->raster))
            return false;
    }
    if (geom.preLitLum)
    {
        for (RwInt32 i = 0; i < geom.numVertices; ++i)
            if (geom.preLitLum[i].alpha != 255) return false;
    }
    return true;
}

extern "C" int psp_port_can_use_prop_lod(const void* base_atomic, const void* lod_atomic)
{
    const RpAtomic* base = (const RpAtomic*)base_atomic;
    const RpAtomic* lod = (const RpAtomic*)lod_atomic;
    return is_opaque_rigid_prop(base) && (!lod || (is_opaque_rigid_prop(lod) &&
           lod->geometry->numTriangles < base->geometry->numTriangles));
}

static bool room_cull_rejects(const RwCamera* camera, const RwSphere& sphere)
{
    if (s_room_cull.active && camera == s_active_cam &&
        !s_room_cull.sphere_visible(sphere.center.x, sphere.center.y, sphere.center.z, sphere.radius))
    {
        ++s_cur_stats.room_sphere_rejects;
        return true;
    }
    return false;
}

static bool occluder_cull_rejects(const RwCamera* camera, const RwSphere& sphere)
{
    if (s_occluder_cull.active_count > 0 && camera == s_active_cam &&
        !s_occluder_cull.sphere_visible(sphere.center.x, sphere.center.y, sphere.center.z, sphere.radius))
    {
        ++s_cur_stats.occluder_sphere_rejects;
        return true;
    }
    return false;
}

bool psp_gu_env_group_occluded(const RwCamera* camera, const RwSphere& sphere, unsigned count)
{
    if (occluder_cull_rejects(camera, sphere))
    {
        s_cur_stats.env_group_culled_atomics += count;
        return true;
    }
    return false;
}

RwFrustumTestResult psp_gu_env_inside_sphere_result(const RwCamera* camera, const RwSphere& sphere)
{
    return room_cull_rejects(camera, sphere) || occluder_cull_rejects(camera, sphere) ?
        rwSPHEREOUTSIDE : rwSPHEREINSIDE;
}

RwFrustumTestResult RwCameraFrustumTestSphere(const RwCamera* camera, const RwSphere* sphere)
{
    if (!camera || !sphere) return rwSPHEREINSIDE;
    if (room_cull_rejects(camera, *sphere)) return rwSPHEREOUTSIDE;
    if (s_draw_distance.active && camera == s_active_cam)
    {
        const RwPlane& p = camera->frustumPlanes[0].plane;
        float dist = p.normal.x * sphere->center.x + p.normal.y * sphere->center.y + p.normal.z * sphere->center.z - p.distance;
        if (dist > sphere->radius ||
            s_draw_distance.sphere_outside_radial(
                s_cam_pos.x, s_cam_pos.y, s_cam_pos.z,
                sphere->center.x, sphere->center.y, sphere->center.z, sphere->radius))
        {
            ++s_cur_stats.distance_sphere_rejects;
            return rwSPHEREOUTSIDE;
        }
    }
    const float cx = sphere->center.x;
    const float cy = sphere->center.y;
    const float cz = sphere->center.z;
    const float r  = sphere->radius;
    const float nr = -r;
    bool partial = false;
    // Order: near(1), left(2), right(4), top(3), bottom(5), far(0) for earliest outside reject.
    for (int k = 0; k < 6; ++k)
    {
        const RwPlane& p = camera->frustumPlanes[kFrustumTestOrder[k]].plane;
        float dist = p.normal.x * cx + p.normal.y * cy + p.normal.z * cz - p.distance;
        if (dist > r) return rwSPHEREOUTSIDE;
        if (dist > nr) partial = true;
    }
    if (occluder_cull_rejects(camera, *sphere)) return rwSPHEREOUTSIDE;
    return partial ? rwSPHEREBOUNDARY : rwSPHEREINSIDE;
}

// ============================================================================
// RpAtomic rendering (static PSP1 GU fast-path + 6-plane CPU clip + RpSkin)
// ============================================================================
static unsigned int lamp_glow_depth_offset(const RwTexture* tex)
{
    // The bus-stop light cones overlap ground/shadows. Keep the opaque pole and
    // ordinary alpha materials on their authored depth; only bias additive glow.
    if (!tex || !s_render_states[rwRENDERSTATEZTESTENABLE] ||
        s_render_states[rwRENDERSTATEZWRITEENABLE] ||
        (uintptr_t)s_render_states[rwRENDERSTATESRCBLEND] != rwBLENDSRCALPHA ||
        (uintptr_t)s_render_states[rwRENDERSTATEDESTBLEND] != rwBLENDONE)
        return 0;
    if (strcmp(tex->name, "light_glow_bc_blue") != 0 &&
        strcmp(tex->name, "light_glow_bc_orange") != 0)
        return 0;
    // Equivalent to a 0.00025 NDC pull towards the camera, observed in Vita
    // v1.2's fixBusLampGlowDepth. PSP uses reversed 16-bit Z: +8, not -8.
    return 8;
}

class PspLampDepthScope
{
    unsigned int previous;
public:
    explicit PspLampDepthScope(const RwTexture* tex) : previous(s_depth_offset)
    {
        unsigned int offset = lamp_glow_depth_offset(tex);
        if (offset != s_depth_offset)
        {
            s_depth_offset = offset;
            sceGuDepthOffset(offset);
        }
        if (offset)
        {
            static bool reported = false;
            if (!reported)
            {
                platform_log("GU: bus-stop additive glow depth offset=+%u texture=%s", offset, tex->name);
                reported = true;
            }
        }
    }
    ~PspLampDepthScope()
    {
        if (s_depth_offset != previous)
        {
            s_depth_offset = previous;
            sceGuDepthOffset(previous);
        }
    }
private:
    PspLampDepthScope(const PspLampDepthScope&);
    PspLampDepthScope& operator=(const PspLampDepthScope&);
};

__attribute__((noinline, cold, optimize("Os")))
static void build_ordered_strips_v2_cold(PspGeometryWrap* gw, const PspGuGeomData* gu)
{
    gw->ordered_strips_ready = 1;
    gw->ordered_strips = psp_ordered_strip_build(gu, kOrderedStripBudget - s_strip_live, allocate_ordered_strips);
    if (gw->ordered_strips)
    {
        s_strip_live += gw->ordered_strips->bytes;
        if (s_strip_live > s_strip_peak) s_strip_peak = s_strip_live;
        ++s_strip_builds;
        sceKernelDcacheWritebackRange(gw->ordered_strips, gw->ordered_strips->bytes);
    }
}

__attribute__((noinline, cold, optimize("Os")))
static void draw_static_psp1_fallback_cold(const PspStaticVertices& src, uint32_t vertex_count,
                                           const RwMatrix* ltm, bool identity, int sphere_cls,
                                           PspStaticMatBinder& mat_binder, bool& model_loaded,
                                           const float* world_anchor = NULL)
{
    if (__builtin_expect(s_dual_pass_rec != NULL, 0)) s_dual_pass_rec->overflow = true;
    mat_binder.bind();
    model_loaded = false;
    const uint32_t kChunkVerts = 1536; // 512 tris
    BfVertex* const s_world_tmp = s_world_tri_tmp;
    for (uint32_t off = 0; off < vertex_count; off += kChunkVerts)
    {
        uint32_t cnt = vertex_count - off;
        if (cnt > kChunkVerts) cnt = kChunkVerts;
        cnt -= (cnt % 3);
        if (cnt == 0) break;

        if (src.is_v24())
        {
            const float ax = (world_anchor && (identity || !ltm)) ? world_anchor[0] : 0.0f;
            const float ay = (world_anchor && (identity || !ltm)) ? world_anchor[1] : 0.0f;
            const float az = (world_anchor && (identity || !ltm)) ? world_anchor[2] : 0.0f;
            for (uint32_t vi = 0; vi < cnt; ++vi)
            {
                const PspGuVertex24& sv = src.v24(off + vi);
                BfVertex& dv = s_world_tmp[vi];
                if (identity || !ltm)
                {
                    psp_copy_psp1_to_bf(sv, dv);
                    dv.x += ax;
                    dv.y += ay;
                    dv.z += az;
                }
                else
                {
                    dv.u = sv.u;
                    dv.v = sv.v;
                    dv.color = psp_pack_psp1_color(sv);
                    dv.x = sv.x * ltm->right.x + sv.y * ltm->up.x + sv.z * ltm->at.x + ltm->pos.x;
                    dv.y = sv.x * ltm->right.y + sv.y * ltm->up.y + sv.z * ltm->at.y + ltm->pos.y;
                    dv.z = sv.x * ltm->right.z + sv.y * ltm->up.z + sv.z * ltm->at.z + ltm->pos.z;
                }
            }
        }
        else
        {
            for (uint32_t vi = 0; vi < cnt; ++vi)
            {
                const PspGuVertex28& sv = src[off + vi];
                BfVertex& dv = s_world_tmp[vi];
                dv.u = sv.u;
                dv.v = sv.v;
                dv.color = psp_pack_psp1_color(sv);
                if (identity || !ltm)
                {
                    dv.x = sv.x;
                    dv.y = sv.y;
                    dv.z = sv.z;
                }
                else
                {
                    dv.x = sv.x * ltm->right.x + sv.y * ltm->up.x + sv.z * ltm->at.x + ltm->pos.x;
                    dv.y = sv.x * ltm->right.y + sv.y * ltm->up.y + sv.z * ltm->at.y + ltm->pos.y;
                    dv.z = sv.x * ltm->right.z + sv.y * ltm->up.z + sv.z * ltm->at.z + ltm->pos.z;
                }
            }
        }
        if (__builtin_expect(s_csn_track_z, 0) && sphere_cls == 0)
            csn_track_world_tris(s_world_tmp, cnt);
        s_cur_stats.static_clip_tris += cnt / 3u;
        draw_world_triangles_clipped(s_world_tmp, cnt, sphere_cls == 0, identity || !ltm);
    }
}

__attribute__((noinline, cold))
static bool check_static_portal_occlusion(const PspMeshChunkBounds* bounds)
{
    const float extent[] = { bounds->ex, bounds->ey, bounds->ez };
    return (s_kitchen_portals.active &&
            s_kitchen_portals.occludes(bounds->cx, bounds->cy, bounds->cz, extent, 0.0f)) ||
           (s_hb03_portals.active &&
            s_hb03_portals.occludes_aabb(bounds->cx, bounds->cy, bounds->cz,
                                         bounds->ex, bounds->ey, bounds->ez));
}

static __attribute__((noinline, cold, optimize("Os")))
void csn_track_static_chunk_cold(const PspFastPlane& near_pl, const PspMeshChunkBounds& b,
                                 const PspStaticVertices& src, uint32_t v_off, uint32_t cnt,
                                 const RwMatrix* ltm, bool identity,
                                 const float* world_anchor = NULL)
{
    if (!csn_track_local_aabb(near_pl, b.cx, b.cy, b.cz, b.ex, b.ey, b.ez))
        csn_track_static_range(src, v_off, cnt, ltm, identity, world_anchor);
}

static inline void build_v6_mesh_model_direct(const RwMatrix* ltm, bool identity,
                                              const PspGuPosQuant16& q, ScePspFMatrix4& mesh_model)
{
    const float ps = q.pos_scale;
    if (identity || !ltm)
    {
        mesh_model.x.x = ps;   mesh_model.x.y = 0.0f; mesh_model.x.z = 0.0f; mesh_model.x.w = 0.0f;
        mesh_model.y.x = 0.0f; mesh_model.y.y = ps;   mesh_model.y.z = 0.0f; mesh_model.y.w = 0.0f;
        mesh_model.z.x = 0.0f; mesh_model.z.y = 0.0f; mesh_model.z.z = ps;   mesh_model.z.w = 0.0f;
        mesh_model.w.x = s_world_model_mat.w.x + q.ox;
        mesh_model.w.y = s_world_model_mat.w.y + q.oy;
        mesh_model.w.z = s_world_model_mat.w.z + q.oz;
        mesh_model.w.w = 1.0f;
        return;
    }
    const float rx = ltm->right.x, ry = ltm->right.y, rz = ltm->right.z;
    const float ux = ltm->up.x,    uy = ltm->up.y,    uz = ltm->up.z;
    const float ax = ltm->at.x,    ay = ltm->at.y,    az = ltm->at.z;
    mesh_model.x.x = rx * ps; mesh_model.x.y = ry * ps; mesh_model.x.z = rz * ps; mesh_model.x.w = 0.0f;
    mesh_model.y.x = ux * ps; mesh_model.y.y = uy * ps; mesh_model.y.z = uz * ps; mesh_model.y.w = 0.0f;
    mesh_model.z.x = ax * ps; mesh_model.z.y = ay * ps; mesh_model.z.z = az * ps; mesh_model.z.w = 0.0f;
    mesh_model.w.x = (ltm->pos.x - s_cam_pos.x) + rx * q.ox + ux * q.oy + ax * q.oz;
    mesh_model.w.y = (ltm->pos.y - s_cam_pos.y) + ry * q.ox + uy * q.oy + ay * q.oz;
    mesh_model.w.z = (ltm->pos.z - s_cam_pos.z) + rz * q.ox + uz * q.oy + az * q.oz;
    mesh_model.w.w = 1.0f;
}

static inline void build_v6_mesh_model(const ScePspFMatrix4& base_model, bool identity,
                                       const PspGuPosQuant16& q, ScePspFMatrix4& mesh_model)
{
    const float ps = q.pos_scale;
    if (identity)
    {
        mesh_model.x.x = ps;   mesh_model.x.y = 0.0f; mesh_model.x.z = 0.0f; mesh_model.x.w = 0.0f;
        mesh_model.y.x = 0.0f; mesh_model.y.y = ps;   mesh_model.y.z = 0.0f; mesh_model.y.w = 0.0f;
        mesh_model.z.x = 0.0f; mesh_model.z.y = 0.0f; mesh_model.z.z = ps;   mesh_model.z.w = 0.0f;
        mesh_model.w.x = s_world_model_mat.w.x + q.ox;
        mesh_model.w.y = s_world_model_mat.w.y + q.oy;
        mesh_model.w.z = s_world_model_mat.w.z + q.oz;
        mesh_model.w.w = 1.0f;
        return;
    }
    mesh_model.x.x = base_model.x.x * ps; mesh_model.x.y = base_model.x.y * ps; mesh_model.x.z = base_model.x.z * ps; mesh_model.x.w = 0.0f;
    mesh_model.y.x = base_model.y.x * ps; mesh_model.y.y = base_model.y.y * ps; mesh_model.y.z = base_model.y.z * ps; mesh_model.y.w = 0.0f;
    mesh_model.z.x = base_model.z.x * ps; mesh_model.z.y = base_model.z.y * ps; mesh_model.z.z = base_model.z.z * ps; mesh_model.z.w = 0.0f;
    mesh_model.w.x = base_model.w.x + base_model.x.x * q.ox + base_model.y.x * q.oy + base_model.z.x * q.oz;
    mesh_model.w.y = base_model.w.y + base_model.x.y * q.ox + base_model.y.y * q.oy + base_model.z.y * q.oz;
    mesh_model.w.z = base_model.w.z + base_model.x.z * q.ox + base_model.y.z * q.oy + base_model.z.z * q.oz;
    mesh_model.w.w = 1.0f;
}

__attribute__((noinline, cold, optimize("Os")))
static void flush_v6_cpu_batch(BfVertex* buf, uint32_t& cnt, bool is_clip, unsigned& clip_gmask,
                               bool use_world, int sphere_cls, PspStaticMatBinder& mat_binder,
                               bool& hw_model_loaded)
{
    if (cnt < 3u)
    {
        cnt = 0u;
        if (is_clip) clip_gmask = 0u;
        return;
    }
    mat_binder.bind();
    ensure_tex_uv_f32();
    if (__builtin_expect(s_csn_track_z, 0) && sphere_cls == 0)
        csn_track_world_tris(buf, cnt);
    if (is_clip)
    {
        s_cur_stats.static_clip_tris += cnt / 3u;
        draw_world_triangles_clipped_planes(s_guard_planes, buf, cnt, true,
                                            clip_gmask ? clip_gmask : 0x3Du, use_world);
        clip_gmask = 0u;
    }
    else
    {
        s_cur_stats.static_fast_tris += cnt / 3u;
        draw_world_triangles_clipped(buf, cnt, false, use_world);
    }
    hw_model_loaded = false;
    cnt = 0u;
}

__attribute__((noinline, cold, optimize("Os")))
static void flush_v6_hw_run(const uint8_t* vbase, const uint16_t* idx, uint32_t stride,
                            uint32_t fmt, const ScePspFMatrix4& base_model,
                            const ScePspFMatrix4& mesh_model, bool identity,
                            uint32_t& hw_start, uint32_t& hw_end,
                            PspStaticMatBinder& mat_binder, bool& hw_model_loaded)
{
    if (hw_end <= hw_start)
    {
        hw_start = 0u;
        hw_end = 0u;
        return;
    }
    mat_binder.bind();
    int base_vtype;
    if (fmt == PSP_GU_MESH_FMT_V24_F32)
    {
        ensure_tex_uv_f32();
        if (identity)
        {
            ensure_world_model();
            hw_model_loaded = false;
        }
        else if (!hw_model_loaded)
        {
            safe_gu_set_model_matrix(&base_model);
            s_model_state = PSP_MODEL_CUSTOM;
            hw_model_loaded = true;
        }
        base_vtype = GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_3D;
    }
    else
    {
        set_gu_tex_q16(true);
        if (!hw_model_loaded)
        {
            safe_gu_set_model_matrix(&mesh_model);
            s_model_state = PSP_MODEL_CUSTOM;
            hw_model_loaded = true;
        }
        base_vtype = ((fmt == PSP_GU_MESH_FMT_V16_C5650) ? GU_COLOR_5650 : GU_COLOR_8888) |
                     GU_TEXTURE_16BIT | GU_VERTEX_16BIT | GU_TRANSFORM_3D;
    }
    const int draw_vtype = base_vtype | (idx ? GU_INDEX_16BIT : 0);
    uint32_t rem = hw_end - hw_start;
    uint32_t off = hw_start;
    while (rem)
    {
        const uint32_t n = rem > 65535u ? 65520u : rem;
        sceGuDrawArray(GU_TRIANGLES, draw_vtype, (int)n,
                       idx ? (idx + off) : NULL,
                       idx ? (const void*)vbase : (const void*)(vbase + (size_t)off * stride));
        note_tex_draw();
        s_cur_stats.draws++;
        s_cur_stats.submitted_tris += n / 3u;
        s_cur_stats.static_fast_tris += n / 3u;
        off += n;
        rem -= n;
    }
    hw_start = 0u;
    hw_end = 0u;
}

__attribute__((noinline, cold, optimize("Os")))
static void csn_track_v6_range_cold(const uint8_t* vbase, const uint16_t* idx, uint32_t fmt,
                                    const PspGuPosQuant16& q, uint32_t v_start, uint32_t v_end,
                                    const RwMatrix* ltm, bool use_world)
{
    if (!csn_should_track_z()) return;
    const float pos_step = q.pos_scale * (1.0f / 32768.0f);
    float best = s_csn_cur_min_z;
    for (uint32_t vi = v_start; vi < v_end; ++vi)
    {
        const uint32_t si = idx ? (uint32_t)idx[vi] : vi;
        float lx, ly, lz;
        if (fmt == PSP_GU_MESH_FMT_V16_C5650)
        {
            const PspGuVertex12C5650& sv = ((const PspGuVertex12C5650*)vbase)[si];
            lx = (float)sv.x * pos_step + q.ox;
            ly = (float)sv.y * pos_step + q.oy;
            lz = (float)sv.z * pos_step + q.oz;
        }
        else if (fmt == PSP_GU_MESH_FMT_V16_C8888)
        {
            const PspGuVertex16& sv = ((const PspGuVertex16*)vbase)[si];
            lx = (float)sv.x * pos_step + q.ox;
            ly = (float)sv.y * pos_step + q.oy;
            lz = (float)sv.z * pos_step + q.oz;
        }
        else
        {
            const PspGuVertex24& sv = ((const PspGuVertex24*)vbase)[si];
            lx = sv.x; ly = sv.y; lz = sv.z;
        }
        float wx = lx, wy = ly, wz = lz;
        if (!use_world)
        {
            wx = lx * ltm->right.x + ly * ltm->up.x + lz * ltm->at.x + ltm->pos.x;
            wy = lx * ltm->right.y + ly * ltm->up.y + lz * ltm->at.y + ltm->pos.y;
            wz = lx * ltm->right.z + ly * ltm->up.z + lz * ltm->at.z + ltm->pos.z;
        }
        const float z = (wx - s_cam_pos.x) * s_cam_at.x +
                        (wy - s_cam_pos.y) * s_cam_at.y +
                        (wz - s_cam_pos.z) * s_cam_at.z;
        if (z > 0.01f && z < best) best = z;
    }
    if (best < s_csn_cur_min_z) csn_record_z(best);
}

__attribute__((noinline, cold))
static void clip_v6_tri_range_cold(const uint8_t* vbase, const uint16_t* idx, uint32_t fmt,
                                   const PspGuPosQuant16& q, uint32_t v_start, uint32_t v_end,
                                   const PspFastPlane* active_clip, const PspFastPlane* active_guard,
                                   unsigned test_cmask, unsigned test_gmask,
                                   const RwMatrix* ltm, bool use_world, int sphere_cls,
                                   BfVertex* fast_buf, uint32_t& fast_cnt,
                                   BfVertex* clip_buf, uint32_t& clip_cnt, unsigned& clip_gmask,
                                   PspStaticMatBinder& mat_binder, bool& hw_model_loaded)
{
    const uint32_t kBatchVerts = 768u;
    const float uv_step = PSP_GU_GLOBAL_UV16_SCALE * (1.0f / 32768.0f);
    const float pos_step = q.pos_scale * (1.0f / 32768.0f);
    unsigned unused_gmask = 0u;

    for (uint32_t vi = v_start; vi < v_end; vi += 3u)
    {
        float lx[3], ly[3], lz[3];
        uint32_t sidx[3];
        for (int k = 0; k < 3; ++k)
        {
            const uint32_t si = idx ? (uint32_t)idx[vi + (uint32_t)k] : (vi + (uint32_t)k);
            sidx[k] = si;
            if (fmt == PSP_GU_MESH_FMT_V16_C5650)
            {
                const PspGuVertex12C5650& sv = ((const PspGuVertex12C5650*)vbase)[si];
                lx[k] = (float)sv.x * pos_step + q.ox;
                ly[k] = (float)sv.y * pos_step + q.oy;
                lz[k] = (float)sv.z * pos_step + q.oz;
            }
            else if (fmt == PSP_GU_MESH_FMT_V16_C8888)
            {
                const PspGuVertex16& sv = ((const PspGuVertex16*)vbase)[si];
                lx[k] = (float)sv.x * pos_step + q.ox;
                ly[k] = (float)sv.y * pos_step + q.oy;
                lz[k] = (float)sv.z * pos_step + q.oz;
            }
            else
            {
                const PspGuVertex24& sv = ((const PspGuVertex24*)vbase)[si];
                lx[k] = sv.x; ly[k] = sv.y; lz[k] = sv.z;
            }
        }

        unsigned c_and = test_cmask;
        unsigned g_or = 0u;
        for (int k = 0; k < 3; ++k)
        {
            unsigned cm = 0u;
            unsigned gm = 0u;
            if (test_cmask & 1u)
            {
                const PspFastPlane& p = active_clip[0];
                if (p.x * lx[k] + p.y * ly[k] + p.z * lz[k] + p.d < 0.0f)
                {
                    cm |= 1u;
                    gm |= (test_gmask & 1u);
                }
            }
            for (unsigned pi = 1u; pi < 6u; ++pi)
            {
                const unsigned bit = 1u << pi;
                if (test_cmask & bit)
                {
                    const PspFastPlane& p = active_clip[pi];
                    if (p.x * lx[k] + p.y * ly[k] + p.z * lz[k] + p.d < 0.0f) cm |= bit;
                }
                if (pi != 1u && (test_gmask & bit))
                {
                    const PspFastPlane& gp = active_guard[pi];
                    if (gp.x * lx[k] + gp.y * ly[k] + gp.z * lz[k] + gp.d < 0.0f) gm |= bit;
                }
            }
            c_and &= cm;
            g_or |= gm;
        }
        if (c_and != 0u)
        {
            ++s_cur_stats.chunk_culled_tris;
            continue;
        }

        BfVertex* dst;
        if (g_or == 0u)
        {
            if (fast_cnt + 3u > kBatchVerts)
                flush_v6_cpu_batch(fast_buf, fast_cnt, false, unused_gmask, use_world, sphere_cls, mat_binder, hw_model_loaded);
            dst = fast_buf + fast_cnt;
            fast_cnt += 3u;
        }
        else
        {
            if (clip_cnt + 3u > kBatchVerts)
                flush_v6_cpu_batch(clip_buf, clip_cnt, true, clip_gmask, use_world, sphere_cls, mat_binder, hw_model_loaded);
            dst = clip_buf + clip_cnt;
            clip_cnt += 3u;
            clip_gmask |= g_or;
        }

        for (int k = 0; k < 3; ++k)
        {
            const uint32_t si = sidx[k];
            float u, v;
            uint32_t col;
            if (fmt == PSP_GU_MESH_FMT_V16_C5650)
            {
                const PspGuVertex12C5650& sv = ((const PspGuVertex12C5650*)vbase)[si];
                u = (float)sv.u * uv_step + PSP_GU_GLOBAL_UV16_OFFSET;
                v = (float)sv.v * uv_step + PSP_GU_GLOBAL_UV16_OFFSET;
                col = psp_gu_unpack_5650_rgba8888(sv.color);
            }
            else if (fmt == PSP_GU_MESH_FMT_V16_C8888)
            {
                const PspGuVertex16& sv = ((const PspGuVertex16*)vbase)[si];
                u = (float)sv.u * uv_step + PSP_GU_GLOBAL_UV16_OFFSET;
                v = (float)sv.v * uv_step + PSP_GU_GLOBAL_UV16_OFFSET;
                col = (uint32_t)sv.r | ((uint32_t)sv.g << 8) | ((uint32_t)sv.b << 16) | ((uint32_t)sv.a << 24);
            }
            else
            {
                const PspGuVertex24& sv = ((const PspGuVertex24*)vbase)[si];
                u = sv.u; v = sv.v;
                col = psp_pack_psp1_color(sv);
            }
            BfVertex& dv = dst[k];
            dv.u = u;
            dv.v = v;
            dv.color = col;
            if (use_world)
            {
                dv.x = lx[k]; dv.y = ly[k]; dv.z = lz[k];
            }
            else
            {
                dv.x = lx[k] * ltm->right.x + ly[k] * ltm->up.x + lz[k] * ltm->at.x + ltm->pos.x;
                dv.y = lx[k] * ltm->right.y + ly[k] * ltm->up.y + lz[k] * ltm->at.y + ltm->pos.y;
                dv.z = lx[k] * ltm->right.z + ly[k] * ltm->up.z + lz[k] * ltm->at.z + ltm->pos.z;
            }
        }
    }
}

__attribute__((noinline, cold, optimize("Os")))
static void draw_static_psp1_v6_clip_cold(const uint8_t* base, const PspGuGeomData* gu,
                                          uint32_t mi, const PspGuMeshEntry& e,
                                          const PspGuPosQuant16& q,
                                          const RwMatrix* ltm, bool identity, int sphere_cls,
                                          const ScePspFMatrix4& base_model,
                                          const PspChunkTestCtx* chunk_ctx,
                                          const PspMeshChunkTable* ctbl,
                                          unsigned mesh_masks,
                                          PspStaticMatBinder& mat_binder)
{
    const uint32_t fmt = psp_gu_mesh_fmt(e);
    const uint32_t stride = psp_gu_mesh_stride(gu, e);
    const uint32_t stored = psp_gu_stored_vertices(e);
    if (stride == 0u || stored == 0u || e.vertex_count < 3u) return;

    const bool use_world = identity || !ltm;
    const uint32_t unique = psp_gu_unique_vertices(e);
    const uint8_t* vbase = base + e.vertex_offset;
    const uint16_t* idx = unique ? (const uint16_t*)(base + psp_gu_index_offset_stride(e, stride)) : NULL;
    const uint32_t aligned_v = e.vertex_count - (e.vertex_count % 3u);

    ScePspFMatrix4 mesh_model __attribute__((aligned(16)));
    if (fmt != PSP_GU_MESH_FMT_V24_F32)
    {
        build_v6_mesh_model(base_model, identity, q, mesh_model);
    }

    const uint32_t kBatchVerts = 768u;
    BfVertex* const fast_buf = s_world_tri_tmp;
    BfVertex* const clip_buf = s_world_tri_tmp + kBatchVerts;
    uint32_t fast_cnt = 0u;
    uint32_t clip_cnt = 0u;
    unsigned clip_gmask = 0u;
    unsigned unused_gmask = 0u;
    bool hw_model_loaded = false;

    if (ctbl && mi < ctbl->mesh_count && ctbl->mesh_chunk_count[mi] > 0u)
    {
        const uint32_t c_base = ctbl->mesh_chunk_offset[mi];
        const uint32_t c_num = ctbl->mesh_chunk_count[mi];
        const uint32_t s_base = ctbl->mesh_super_offset[mi];
        const uint32_t s_num = ctbl->mesh_super_count[mi];

        uint32_t hw_start = 0u;
        uint32_t hw_end = 0u;
        int16_t super_res[32];

        for (uint32_t si = 0u; si < s_num; ++si)
        {
            if (s_num > 1u && (si & 31u) == 0u)
            {
                uint32_t bn = s_num - si;
                if (bn > 32u) bn = 32u;
                classify_child_chunks_batch(chunk_ctx, &ctbl->supers[s_base + si],
                                            bn, mesh_masks, super_res);
            }
            const uint32_t c_start = si * PSP_SUPER_CHUNKS;
            uint32_t c_end = c_start + PSP_SUPER_CHUNKS;
            if (c_end > c_num) c_end = c_num;
            const uint32_t sv_off = c_start * PSP_CHUNK_VERTS;
            if (sv_off >= aligned_v) break;
            uint32_t scnt = aligned_v - sv_off;
            const uint32_t max_scnt = (c_end - c_start) * PSP_CHUNK_VERTS;
            if (scnt > max_scnt) scnt = max_scnt;
            scnt -= (scnt % 3u);
            if (scnt < 3u) break;

            unsigned s_masks = mesh_masks;
            const bool multi_child = (c_end - c_start) > 1u;
            if (multi_child)
            {
                const PspMeshChunkBounds& sb = ctbl->supers[s_base + si];
                const int sres = (s_num > 1u) ? (int)super_res[si & 31u] : (int)mesh_masks;
                if (sres < 0)
                {
                    if (hw_end > hw_start)
                        flush_v6_hw_run(vbase, idx, stride, fmt, base_model, mesh_model, identity,
                                        hw_start, hw_end, mat_binder, hw_model_loaded);
                    s_cur_stats.chunk_culled_tris += scnt / 3u;
                    s_cur_stats.culled++;
                    continue;
                }
                s_masks = (unsigned)sres;
                if ((s_masks & 0xFF00u) == 0u)
                {
                    if (__builtin_expect(s_csn_track_z, 0) && sphere_cls == 0)
                    {
                        if (!csn_track_local_aabb(chunk_ctx->clip_pl[0], sb.cx, sb.cy, sb.cz, sb.ex, sb.ey, sb.ez))
                            csn_track_v6_range_cold(vbase, idx, fmt, q, sv_off, sv_off + scnt, ltm, use_world);
                    }
                    if (fast_cnt > 0u)
                        flush_v6_cpu_batch(fast_buf, fast_cnt, false, unused_gmask, use_world, sphere_cls, mat_binder, hw_model_loaded);
                    if (clip_cnt > 0u)
                        flush_v6_cpu_batch(clip_buf, clip_cnt, true, clip_gmask, use_world, sphere_cls, mat_binder, hw_model_loaded);
                    if (hw_end == sv_off && hw_end > hw_start)
                    {
                        hw_end = sv_off + scnt;
                    }
                    else
                    {
                        if (hw_end > hw_start)
                            flush_v6_hw_run(vbase, idx, stride, fmt, base_model, mesh_model, identity,
                                            hw_start, hw_end, mat_binder, hw_model_loaded);
                        hw_start = sv_off;
                        hw_end = sv_off + scnt;
                    }
                    continue;
                }
            }

            int16_t child_res[PSP_SUPER_CHUNKS];
            const uint32_t child_cnt = c_end - c_start;
            if (multi_child)
            {
                classify_child_chunks_batch(chunk_ctx, &ctbl->chunks[c_base + c_start],
                                            child_cnt, s_masks, child_res);
            }
            else if (s_num > 1u)
            {
                child_res[0] = super_res[si & 31u];
            }
            else
            {
                child_res[0] = (int16_t)mesh_masks;
            }

            for (uint32_t ci = c_start; ci < c_end; ++ci)
            {
                const uint32_t v_off = ci * PSP_CHUNK_VERTS;
                if (v_off >= aligned_v) break;
                uint32_t cnt = aligned_v - v_off;
                if (cnt > PSP_CHUNK_VERTS) cnt = PSP_CHUNK_VERTS;
                cnt -= (cnt % 3u);
                if (cnt < 3u) break;

                const int cres = (int)child_res[ci - c_start];
                if (cres < 0)
                {
                    if (hw_end > hw_start)
                        flush_v6_hw_run(vbase, idx, stride, fmt, base_model, mesh_model, identity,
                                        hw_start, hw_end, mat_binder, hw_model_loaded);
                    s_cur_stats.chunk_culled_tris += cnt / 3u;
                    s_cur_stats.culled++;
                    continue;
                }

                const unsigned guard_mask = ((unsigned)cres >> 8) & 0x3Du;
                if (guard_mask == 0u)
                {
                    if (__builtin_expect(s_csn_track_z, 0) && sphere_cls == 0)
                    {
                        const PspMeshChunkBounds& cb = ctbl->chunks[c_base + ci];
                        if (!csn_track_local_aabb(chunk_ctx->clip_pl[0], cb.cx, cb.cy, cb.cz, cb.ex, cb.ey, cb.ez))
                            csn_track_v6_range_cold(vbase, idx, fmt, q, v_off, v_off + cnt, ltm, use_world);
                    }
                    if (fast_cnt > 0u)
                        flush_v6_cpu_batch(fast_buf, fast_cnt, false, unused_gmask, use_world, sphere_cls, mat_binder, hw_model_loaded);
                    if (clip_cnt > 0u)
                        flush_v6_cpu_batch(clip_buf, clip_cnt, true, clip_gmask, use_world, sphere_cls, mat_binder, hw_model_loaded);
                    if (hw_end == v_off && hw_end > hw_start)
                    {
                        hw_end = v_off + cnt;
                    }
                    else
                    {
                        if (hw_end > hw_start)
                            flush_v6_hw_run(vbase, idx, stride, fmt, base_model, mesh_model, identity,
                                            hw_start, hw_end, mat_binder, hw_model_loaded);
                        hw_start = v_off;
                        hw_end = v_off + cnt;
                    }
                    continue;
                }

                if (hw_end > hw_start)
                    flush_v6_hw_run(vbase, idx, stride, fmt, base_model, mesh_model, identity,
                                    hw_start, hw_end, mat_binder, hw_model_loaded);

                clip_v6_tri_range_cold(vbase, idx, fmt, q, v_off, v_off + cnt,
                                       chunk_ctx->clip_pl, chunk_ctx->guard_pl,
                                       (unsigned)cres & 0x3Fu, guard_mask,
                                       ltm, use_world, sphere_cls,
                                       fast_buf, fast_cnt, clip_buf, clip_cnt, clip_gmask,
                                       mat_binder, hw_model_loaded);
            }
        }
        if (hw_end > hw_start)
            flush_v6_hw_run(vbase, idx, stride, fmt, base_model, mesh_model, identity,
                            hw_start, hw_end, mat_binder, hw_model_loaded);
    }
    else
    {
        clip_v6_tri_range_cold(vbase, idx, fmt, q, 0u, aligned_v,
                               chunk_ctx->clip_pl, chunk_ctx->guard_pl,
                               mesh_masks & 0x3Fu, mesh_masks & 0x3Du,
                               ltm, use_world, sphere_cls,
                               fast_buf, fast_cnt, clip_buf, clip_cnt, clip_gmask,
                               mat_binder, hw_model_loaded);
    }
    flush_v6_cpu_batch(fast_buf, fast_cnt, false, unused_gmask, use_world, sphere_cls, mat_binder, hw_model_loaded);
    flush_v6_cpu_batch(clip_buf, clip_cnt, true, clip_gmask, use_world, sphere_cls, mat_binder, hw_model_loaded);
}

__attribute__((noinline, cold, optimize("Os")))
static void draw_static_psp1_v6_v24_cold(const uint8_t* base, const PspGuMeshEntry& e,
                                         const ScePspFMatrix4& base_model, bool identity,
                                         bool& base_model_loaded, bool& mesh_model_loaded)
{
    ensure_tex_uv_f32();
    if (identity)
    {
        ensure_world_model();
        base_model_loaded = false;
    }
    else if (!base_model_loaded)
    {
        safe_gu_set_model_matrix(&base_model);
        s_model_state = PSP_MODEL_CUSTOM;
        base_model_loaded = true;
    }
    mesh_model_loaded = false;
    const uint32_t unique = psp_gu_unique_vertices(e);
    const uint8_t* vptr = base + e.vertex_offset;
    const uint16_t* idx = unique ? (const uint16_t*)(base + psp_gu_index_offset_stride(e, sizeof(PspGuVertex24))) : NULL;
    const int draw_vtype = GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_3D |
                           (unique ? GU_INDEX_16BIT : 0);
    uint32_t rem = e.vertex_count;
    uint32_t off = 0u;
    while (rem)
    {
        const uint32_t n = rem > 65535u ? 65520u : rem;
        sceGuDrawArray(GU_TRIANGLES, draw_vtype, (int)n,
                       idx ? (idx + off) : NULL,
                       idx ? (const void*)vptr : (const void*)(vptr + (size_t)off * sizeof(PspGuVertex24)));
        note_tex_draw();
        s_cur_stats.draws++;
        s_cur_stats.submitted_tris += n / 3u;
        s_cur_stats.static_fast_tris += n / 3u;
        off += n;
        rem -= n;
    }
}

__attribute__((noinline))
static void draw_static_psp1_v6(PspGeometryWrap* gw, const PspGuGeomData* gu,
                                const RwMatrix* ltm, bool identity, int sphere_cls,
                                RwTexture* override_tex)
{
    RpGeometry* geom = &gw->geom;
    const uint8_t* base = (const uint8_t*)gu;
    const PspGuMeshEntry* entries = (const PspGuMeshEntry*)(base + sizeof(PspGuGeomData));
    const PspGuPosQuant16* pquants = psp_gu_pos_quant_table(gu);
    if (!pquants) return;

    ScePspFMatrix4 base_model __attribute__((aligned(16)));
    bool base_model_ready = false;
    PspFastPlane* const local_clip = (PspFastPlane*)psp_scratchpad()->local_clip;
    PspFastPlane* const local_guard = (PspFastPlane*)psp_scratchpad()->local_guard;
    PspChunkTestCtx chunk_ctx;
    chunk_ctx.clip_s4 = &s_simd_clip_planes;
    chunk_ctx.clip_pl = s_fast_clip_planes;
    chunk_ctx.guard_pl = s_fast_guard_planes;
    const bool need_cull = (sphere_cls != 1 && s_clip_planes_valid);
    const bool single_mesh = (gu->mesh_count == 1u);
    if (!identity && ltm)
    {
        if (!single_mesh)
        {
            psp_rwmat_to_cam_rel(*ltm, s_cam_pos, base_model);
            base_model_ready = true;
        }
        if (need_cull)
        {
            PspSimdPlane4& local_clip_s4 = *(PspSimdPlane4*)&psp_scratchpad()->simd_local_clip;
            prepare_local_planes_for_static(ltm, local_clip, local_guard, local_clip_s4);
            chunk_ctx.clip_s4 = &local_clip_s4;
            chunk_ctx.clip_pl = local_clip;
            chunk_ctx.guard_pl = local_guard;
        }
    }
    else if (!single_mesh)
    {
        base_model = s_world_model_mat;
        base_model_ready = true;
    }

    const PspMeshChunkTable* ctbl = NULL;
    if (need_cull)
    {
        if (__builtin_expect(!gw->psp_gu_chunks, 0))
            build_psp_gu_chunks(gw);
        ctbl = gw->psp_gu_chunks;
    }

    bool base_model_loaded = false;
    bool mesh_model_loaded = false;
    PspGuPosQuant16 loaded_q = { 0.0f, 0.0f, 0.0f, 0.0f };

    for (uint32_t mi = 0u; mi < gu->mesh_count; ++mi)
    {
        const PspGuMeshEntry& e = entries[mi];
        if (e.vertex_count < 3u) continue;
        const uint32_t fmt = psp_gu_mesh_fmt(e);
        const uint32_t stride = psp_gu_mesh_stride(gu, e);
        if (stride == 0u) continue;
        const PspGuPosQuant16& q = pquants[mi];

        int mesh_cls = need_cull ? 0 : 1;
        unsigned mesh_masks = 0x3D3Fu;
        if (need_cull && ctbl && mi < ctbl->mesh_count && ctbl->mesh_chunk_count[mi] > 0u)
        {
            ++s_cur_stats.mesh_tests;
            const PspMeshChunkBounds& mb = ctbl->meshes[mi];
            const int mres = classify_chunk_fast_simd4_packed(&chunk_ctx, &mb);
            if (mres < 0)
            {
                ++s_cur_stats.mesh_rejects;
                ++s_cur_stats.culled;
                s_cur_stats.chunk_culled_tris += e.vertex_count / 3u;
                continue;
            }
            mesh_masks = (unsigned)mres;
            if ((mesh_masks & 0xFF00u) == 0u)
            {
                if (__builtin_expect(!s_csn_track_z, 1) || sphere_cls != 0 ||
                    csn_track_local_aabb(chunk_ctx.clip_pl[0], mb.cx, mb.cy, mb.cz, mb.ex, mb.ey, mb.ez))
                {
                    mesh_cls = 1;
                    ++s_cur_stats.mesh_inside;
                }
            }
        }

        RpMaterial* mat = (geom->matList.materials && e.material_index < (uint32_t)geom->matList.numMaterials)
                              ? geom->matList.materials[e.material_index]
                              : NULL;
        RwTexture* tex = override_tex ? override_tex : (mat ? mat->texture : NULL);
        const RwRGBA* mcol = mat ? &mat->color : NULL;
        bool mod_col = mcol && (mcol->red != 255 || mcol->green != 255 || mcol->blue != 255 || mcol->alpha != 255);

        if (mesh_cls != 1)
        {
            if (!base_model_ready)
            {
                if (!identity && ltm) psp_rwmat_to_cam_rel(*ltm, s_cam_pos, base_model);
                else base_model = s_world_model_mat;
                base_model_ready = true;
            }
            PspStaticMatBinder mat_binder(tex, mcol, mod_col);
            draw_static_psp1_v6_clip_cold(base, gu, mi, e, q, ltm, identity, sphere_cls,
                                          base_model, &chunk_ctx, ctbl, mesh_masks, mat_binder);
            base_model_loaded = false;
            mesh_model_loaded = false;
            continue;
        }

        // Fast inline material bind for consecutive same-bucket opaque/tinted props:
        // avoids 3 noinline calls (bind_slow -> bind_psp_raster_fast -> set_hw_modulate).
        const bool mod_fast_ok = !s_inst_mod.active && (
            !mod_col
                ? !s_hw_mod_enabled
                : (s_hw_mod_enabled && s_hw_mod_abgr ==
                   ((uint32_t)mcol->red | ((uint32_t)mcol->green << 8) |
                    ((uint32_t)mcol->blue << 16) | ((uint32_t)mcol->alpha << 24))));
        const bool mat_fast_hit =
            tex && tex->raster != NULL &&
            s_tex_enabled && !s_rs_raster_dirty && s_bound_filter_valid &&
            tex->raster == s_bound_raster &&
            tex->filterAddressing == s_bound_filter_addr &&
            tex->raster->palette == s_bound_palette &&
            mod_fast_ok &&
            s_depth_offset == 0u &&
            ((const PspRasterWrap*)tex->raster)->depth_bias_flags == 0u;

        PspStaticMatBinder mat_binder(tex, mcol, mod_col);
        if (!mat_fast_hit)
        {
            mat_binder.bind();
        }
        if (__builtin_expect(fmt == PSP_GU_MESH_FMT_V24_F32, 0))
        {
            if (!base_model_ready)
            {
                if (!identity && ltm) psp_rwmat_to_cam_rel(*ltm, s_cam_pos, base_model);
                else base_model = s_world_model_mat;
                base_model_ready = true;
            }
            draw_static_psp1_v6_v24_cold(base, e, base_model, identity, base_model_loaded, mesh_model_loaded);
            continue;
        }

        set_gu_tex_q16(true);
        if (!mesh_model_loaded ||
            loaded_q.ox != q.ox || loaded_q.oy != q.oy || loaded_q.oz != q.oz ||
            loaded_q.pos_scale != q.pos_scale)
        {
            ScePspFMatrix4 mesh_model __attribute__((aligned(16)));
            if (base_model_ready)
                build_v6_mesh_model(base_model, identity, q, mesh_model);
            else
                build_v6_mesh_model_direct(ltm, identity, q, mesh_model);
            safe_gu_set_model_matrix(&mesh_model);
            s_model_state = PSP_MODEL_CUSTOM;
            loaded_q = q;
            mesh_model_loaded = true;
            base_model_loaded = false;
        }
        const int base_vtype = ((fmt == PSP_GU_MESH_FMT_V16_C5650) ? GU_COLOR_5650 : GU_COLOR_8888) |
                               GU_TEXTURE_16BIT | GU_VERTEX_16BIT | GU_TRANSFORM_3D;
        const uint32_t unique = psp_gu_unique_vertices(e);
        const uint8_t* vptr = base + e.vertex_offset;
        const uint16_t* idx = unique ? (const uint16_t*)(base + psp_gu_index_offset_stride(e, stride)) : NULL;
        const int draw_vtype = base_vtype | (unique ? GU_INDEX_16BIT : 0);
        uint32_t rem = e.vertex_count;
        uint32_t off = 0u;
        while (rem)
        {
            const uint32_t n = rem > 65535u ? 65520u : rem;
            sceGuDrawArray(GU_TRIANGLES, draw_vtype, (int)n,
                           idx ? (idx + off) : NULL,
                           idx ? (const void*)vptr : (const void*)(vptr + (size_t)off * stride));
            note_tex_draw();
            s_cur_stats.draws++;
            s_cur_stats.submitted_tris += n / 3u;
            s_cur_stats.static_fast_tris += n / 3u;
            off += n;
            rem -= n;
        }
    }
    if (__builtin_expect(s_hw_mod_enabled, 0)) disable_hw_modulate();
}

__attribute__((noinline))
static void filter_chunks_radial_xz(const PspMeshChunkBounds* chunks, uint32_t count,
                                    float cam_x, float cam_z, float rad_sq, int16_t* io_res)
{
    for (uint32_t k = 0u; k < count; ++k)
    {
        if (io_res[k] < 0) continue;
        const PspMeshChunkBounds& b = chunks[k];
        if (PspDrawDistance::aabb_outside_radial_xz(cam_x, cam_z, b.cx, b.cz, b.ex, b.ez, rad_sq))
        {
            io_res[k] = -1;
        }
    }
}

__attribute__((noinline, optimize("Os")))
static void prepare_static_lighting(PspGeometryWrap* gw)
{
    if (gw->static_light_ready) return;
    gw->static_light_ready = 1;
    const RpGeometry& geom = gw->geom;
    // Some lit rigid props (bus-stop pole and its LOD) store a zero prelight
    // contribution. Their RGB comes from lighting on the original platform.
    // Keep authored, nonzero baked colors and glow alpha exactly as stored.
    // iModelRender temporarily clears PRELIT when a light kit is active. The
    // stored prelight array still identifies these props and must be inspected.
    if (gw->skin || !(geom.flags & rpGEOMETRYLIGHT) ||
        !geom.preLitLum || geom.numVertices <= 0)
        return;
    for (RwInt32 i = 0; i < geom.numVertices; ++i)
    {
        const RwRGBA& c = geom.preLitLum[i];
        if (c.red || c.green || c.blue) return;
    }
    PspGuGeomData* gu = gw->psp_gu_data;
    if (!gu || gw->psp_gu_size < sizeof(*gu) || gu->magic != 0x31505350u ||
        gu->vertex_stride != sizeof(PspGuVertex28) ||
        gu->mesh_count > (gw->psp_gu_size - sizeof(*gu)) / sizeof(PspGuMeshEntry))
        return;
    uint8_t* base = (uint8_t*)gu;
    const PspGuMeshEntry* entries = (const PspGuMeshEntry*)(gu + 1);
    const uint32_t data_start = sizeof(*gu) + gu->mesh_count * sizeof(PspGuMeshEntry);
    for (uint32_t m = 0; m < gu->mesh_count; ++m)
    {
        const PspGuMeshEntry& e = entries[m];
        if (e.vertex_offset < data_start || e.vertex_offset > gw->psp_gu_size ||
            psp_gu_stored_vertices(e) > (gw->psp_gu_size - e.vertex_offset) / sizeof(PspGuVertex28))
            return;
    }
    for (uint32_t m = 0; m < gu->mesh_count; ++m)
    {
        const PspGuMeshEntry& e = entries[m];
        PspGuVertex28* v = (PspGuVertex28*)(base + e.vertex_offset);
        for (uint32_t i = 0; i < psp_gu_stored_vertices(e); ++i)
        {
            // Same ambient + directional approximation as build_skin_cache().
            float intensity = 0.65f;
            if (geom.flags & rpGEOMETRYNORMALS)
            {
                float d = (v[i].nx * 0.28f + v[i].ny * 0.82f + v[i].nz * 0.50f) / 127.0f;
                if (d < 0.0f) d = 0.0f;
                intensity = 0.58f + 0.42f * d;
            }
            uint32_t lit = (uint32_t)(intensity * 255.0f + 0.5f);
            if (lit > 255u) lit = 255u;
            v[i].r = v[i].g = v[i].b = (uint8_t)lit;
        }
    }
    sceKernelDcacheWritebackRange(gu, gw->psp_gu_size);
}

static void draw_static_psp1_atomic(PspGeometryWrap* gw, const PspGuGeomData* gu,
                                    const RwMatrix* ltm, bool identity, int sphere_cls,
                                    RwTexture* override_tex)
{
    if (psp_gu_is_v6(gu))
    {
        draw_static_psp1_v6(gw, gu, ltm, identity, sphere_cls, override_tex);
        return;
    }
    const PspStaticProfileScope profile;
    const bool radial_cull_active = identity && s_draw_distance.active && s_clip_planes_valid;
    const float radial_r = radial_cull_active ? PspDrawDistance::radial_cull_radius(s_draw_distance.far_z) : 0.0f;
    const float radial_r_sq = radial_r * radial_r;
    RpGeometry* geom = &gw->geom;
    if (__builtin_expect(!gw->static_light_ready, 0))
    {
        prepare_static_lighting(gw);
    }
    // Immutable static world PSP1 v2 meshes build ordered strip topology once;
    // PSP1 v3 embeds offline WorldStrip tables directly in gw->psp_gu_data (0 builds, 0 RAM).
    if (__builtin_expect(s_ordered_strips_enabled && s_static_world_scope && identity && !gw->skin &&
        !gw->skin_morph_dynamic && !gw->ordered_strips_ready && gu->version < 3u, 0))
    {
        build_ordered_strips_v2_cold(gw, gu);
    }
    const uint8_t* base = (const uint8_t*)gu;
    const PspGuMeshEntry* entries = (const PspGuMeshEntry*)(base + 16);

    ScePspFMatrix4 psp_model;
    bool model_loaded = false;
    const float* const world_anchor = (identity && gw->has_world_anchor) ? gw->world_anchor : NULL;
    const BfPlane* guard_planes_use = s_guard_planes;
    const PspFastPlane* fast_guard_planes_use = s_fast_guard_planes;
    if (world_anchor && sphere_cls == 0 && s_clip_planes_valid)
    {
        const float ax = world_anchor[0], ay = world_anchor[1], az = world_anchor[2];
        if (!s_cached_anchor_planes_valid ||
            s_cached_anchor_epoch != s_cull_epoch ||
            s_cached_anchor_x != ax || s_cached_anchor_y != ay || s_cached_anchor_z != az)
        {
            for (int pi = 0; pi < 6; ++pi)
            {
                psp_shift_plane_by_anchor(s_guard_planes[pi], ax, ay, az, s_cached_anchor_guard[pi]);
                psp_shift_plane_by_anchor(s_fast_guard_planes[pi], ax, ay, az, s_cached_anchor_fast_guard[pi]);
            }
            s_cached_anchor_x = ax;
            s_cached_anchor_y = ay;
            s_cached_anchor_z = az;
            s_cached_anchor_epoch = s_cull_epoch;
            s_cached_anchor_planes_valid = true;
        }
        guard_planes_use = s_cached_anchor_guard;
        fast_guard_planes_use = s_cached_anchor_fast_guard;
    }
    PspFastPlane* const local_clip = (PspFastPlane*)psp_scratchpad()->local_clip;
    PspFastPlane* const local_guard = (PspFastPlane*)psp_scratchpad()->local_guard;
    PspChunkTestCtx chunk_ctx;
    chunk_ctx.clip_s4 = &s_simd_clip_planes;
    chunk_ctx.clip_pl = s_fast_clip_planes;
    chunk_ctx.guard_pl = s_fast_guard_planes;
    if (!identity && ltm)
    {
        psp_rwmat_to_cam_rel(*ltm, s_cam_pos, psp_model);
        if (sphere_cls == 0 && s_clip_planes_valid)
        {
            PspSimdPlane4& local_clip_s4 = *(PspSimdPlane4*)&psp_scratchpad()->simd_local_clip;
            prepare_local_planes_for_static(ltm, local_clip, local_guard, local_clip_s4);
            chunk_ctx.clip_s4 = &local_clip_s4;
            chunk_ctx.clip_pl = local_clip;
            chunk_ctx.guard_pl = local_guard;
        }
    }

    PspMeshChunkTable* ctbl = NULL;
    const bool test_kitchen_portals = identity && s_static_world_scope &&
                                      (s_kitchen_portals.active || s_hb03_portals.active);
    if ((sphere_cls == 0 && s_clip_planes_valid) || test_kitchen_portals)
    {
        if (__builtin_expect(!gw->psp_gu_chunks, 0))
        {
            build_psp_gu_chunks(gw);
        }
        ctbl = gw->psp_gu_chunks;
    }

    for (uint32_t mi = 0; mi < gu->mesh_count; ++mi)
    {
        const PspGuMeshEntry& e = entries[mi];
        if (e.vertex_count < 3) continue;
        if (__builtin_expect(s_dual_pass_rec != NULL, 0)) s_dual_pass_rec->cur_mesh = (uint16_t)mi;
        // PSP1 table and indices were validated by the stream loader.

        int mesh_cls = sphere_cls;
        int mesh_guard_cls = -2; // no material-mesh test performed
        unsigned mesh_masks = 0x3D3Fu;
        const PspMeshChunkBounds* bounds = ctbl && mi < ctbl->mesh_count &&
            ctbl->mesh_chunk_count[mi] ? &ctbl->meshes[mi] : NULL;
        if (__builtin_expect(bounds && test_kitchen_portals, 0))
        {
            if (check_static_portal_occlusion(bounds))
            {
                ++s_cur_stats.kitchen_portal_meshes;
                s_cur_stats.chunk_culled_tris += e.vertex_count / 3u;
                continue;
            }
        }
        bool mesh_radial_straddle = false;
        if (radial_cull_active && bounds)
        {
            if (sphere_cls == 0 &&
                PspDrawDistance::aabb_outside_radial_xz(s_cam_pos.x, s_cam_pos.z,
                                                        bounds->cx, bounds->cz,
                                                        bounds->ex, bounds->ez, radial_r_sq))
            {
                ++s_cur_stats.distance_sphere_rejects;
                ++s_cur_stats.mesh_rejects;
                ++s_cur_stats.culled;
                s_cur_stats.chunk_culled_tris += e.vertex_count / 3u;
                continue;
            }
            mesh_radial_straddle = !PspDrawDistance::aabb_inside_radial_xz(
                s_cam_pos.x, s_cam_pos.z, bounds->cx, bounds->cz, bounds->ex, bounds->ez, radial_r_sq);
        }
        if (bounds && sphere_cls == 0)
        {
            ++s_cur_stats.mesh_tests;
            int mres = classify_chunk_fast_simd4_packed(&chunk_ctx, bounds);
            if (mres < 0)
            {
                ++s_cur_stats.mesh_rejects;
                ++s_cur_stats.culled;
                s_cur_stats.chunk_culled_tris += e.vertex_count / 3u;
                continue;
            }
            mesh_masks = (unsigned)mres;
            mesh_guard_cls = (mesh_masks & 0xFF00u) == 0u ? 1 : 0;
            // Only bypass children when inside the actual frustum (and radial XZ circle for
            // large world meshes), or for small meshes (<=8 chunks = <=64 tris = 1 superchunk)
            // already safely inside GE guardband.
            if (((mesh_masks & 0x3Fu) == 0u && !mesh_radial_straddle) ||
                (mesh_guard_cls == 1 && ctbl->mesh_chunk_count[mi] <= 8u))
            {
                mesh_cls = 1;
                ++s_cur_stats.mesh_inside;
                if (__builtin_expect(s_csn_track_z, 0))
                    csn_track_static_chunk_cold(chunk_ctx.clip_pl[0], *bounds,
                                                PspStaticVertices(base, e, mi), 0u, e.vertex_count,
                                                ltm, identity, world_anchor);
            }
        }

        RpMaterial* mat = (geom->matList.materials && e.material_index < (uint32_t)geom->matList.numMaterials)
                              ? geom->matList.materials[e.material_index]
                              : NULL;
        RwTexture* tex = override_tex ? override_tex : (mat ? mat->texture : NULL);
        const RwRGBA* mcol = mat ? &mat->color : NULL;
        bool mod_col = mcol && (mcol->red != 255 || mcol->green != 255 || mcol->blue != 255 || mcol->alpha != 255);
        PspStaticMatBinder mat_binder(tex, mcol, mod_col);

        PspStaticVertices src(base, e, mi);
        PspOrderedStripMesh offline_strip;
        if (s_ordered_strips_enabled && s_static_world_scope && identity && !gw->skin_morph_dynamic &&
            s_render_states[rwRENDERSTATESHADEMODE] != (void*)rwSHADEMODEFLAT)
        {
            if (psp_gu_offline_strip_mesh(base, e, offline_strip))
            {
                src.strip = &offline_strip;
            }
            else if (gw->ordered_strips)
            {
                src.strip = &gw->ordered_strips->meshes()[mi];
            }
        }

        if (src.indices)
        {
            static bool reported = false;
            if (__builtin_expect(!reported, 0))
            {
                platform_log("GU: indexed static PSP1 v%u stride=%u active elements=%u unique=%u offline_strip=%u",
                             (unsigned)gu->version, (unsigned)gu->vertex_stride, e.vertex_count, psp_gu_unique_vertices(e),
                             (e.flags & PSP_GU_MESH_HAS_STRIP) ? 1u : 0u);
                reported = true;
            }
        }

        // Fast path: completely inside frustum/guardband (both unmodulated and GE-tinted)
        if (mesh_cls == 1)
        {
            mat_binder.bind();
            if (identity)
            {
                ensure_static_world_model(world_anchor);
            }
            else if (!model_loaded)
            {
                safe_gu_set_model_matrix(&psp_model);
                s_model_state = PSP_MODEL_CUSTOM;
                model_loaded = true;
            }
            draw_static_elements(src, e.vertex_count);
            continue;
        }

        // Coarse sphere intersected frustum/guardband (common for 150-330m world JSP atomics).
        // Use AABB hierarchy (material mesh -> 64-tri superchunks -> 8-tri chunks) to cull off-screen
        // geometry, submit safe runs directly to PSP GE with zero CPU copy/clip, and batch all
        // guardband-straddling chunks into a single clipped drawcall per mesh.
        if (mesh_cls == 0 && s_clip_planes_valid)
        {
            if (ctbl && mi < ctbl->mesh_count && ctbl->mesh_chunk_count[mi] > 0)
            {
                const uint32_t c_base = ctbl->mesh_chunk_offset[mi];
                const uint32_t c_num = ctbl->mesh_chunk_count[mi];
                const uint32_t s_base = ctbl->mesh_super_offset[mi];
                const uint32_t s_num = ctbl->mesh_super_count[mi];
                const uint32_t aligned_v = e.vertex_count - (e.vertex_count % 3u);

                uint32_t hw_start = 0;
                uint32_t hw_end = 0;
                int16_t super_res[32];

                // Fast guardband-safe superchunk-only path: when mesh_guard_mask == 0, every
                // non-culled superchunk is guaranteed inside GE guardband (scls == 1), so no
                // child chunks, guard planes, c-r masks, or CPU clipping can ever trigger.
                if (mesh_guard_cls == 1)
                {
                    const unsigned mesh_clip_mask = mesh_masks & 0x3Fu;
                    for (uint32_t si = 0; si < s_num; ++si)
                    {
                        if (mesh_clip_mask != 2u && (si & 31u) == 0u)
                        {
                            uint32_t bn = s_num - si;
                            if (bn > 32u) bn = 32u;
                            classify_child_chunks_batch(&chunk_ctx, &ctbl->supers[s_base + si],
                                                        bn, mesh_clip_mask, super_res);
                            if (mesh_radial_straddle)
                                filter_chunks_radial_xz(&ctbl->supers[s_base + si], bn,
                                                        s_cam_pos.x, s_cam_pos.z, radial_r_sq, super_res);
                        }
                        const uint32_t c_start = si * PSP_SUPER_CHUNKS;
                        uint32_t c_end = c_start + PSP_SUPER_CHUNKS;
                        if (c_end > c_num) c_end = c_num;
                        const uint32_t sv_off = c_start * PSP_CHUNK_VERTS;
                        if (sv_off >= aligned_v) break;
                        uint32_t scnt = aligned_v - sv_off;
                        const uint32_t max_scnt = (c_end - c_start) * PSP_CHUNK_VERTS;
                        if (scnt > max_scnt) scnt = max_scnt;
                        scnt -= (scnt % 3u);
                        if (scnt < 3) break;

                        const PspMeshChunkBounds& sb = ctbl->supers[s_base + si];
                        bool outside;
                        if (mesh_clip_mask == 2u)
                        {
                            const PspFastPlane& fp = chunk_ctx.clip_pl[1];
                            outside = ((fp.x * sb.cx + fp.y * sb.cy + fp.z * sb.cz + fp.d) +
                                       (fp.ax * sb.ex + fp.ay * sb.ey + fp.az * sb.ez)) < 0.0f;
                            if (!outside && mesh_radial_straddle)
                            {
                                int16_t r_chk = 0;
                                filter_chunks_radial_xz(&sb, 1u, s_cam_pos.x, s_cam_pos.z, radial_r_sq, &r_chk);
                                outside = (r_chk < 0);
                            }
                        }
                        else
                        {
                            outside = (super_res[si & 31u] < 0);
                        }
                        if (outside)
                        {
                            if (hw_end > hw_start)
                            {
                                mat_binder.bind();
                                flush_static_hw_run(src, hw_start, hw_end, identity, model_loaded, psp_model, world_anchor);
                            }
                            s_cur_stats.chunk_culled_tris += scnt / 3u;
                            s_cur_stats.culled++;
                            continue;
                        }
                        if (__builtin_expect(s_csn_track_z, 0))
                            csn_track_static_chunk_cold(chunk_ctx.clip_pl[0], sb, src, sv_off, scnt, ltm, identity, world_anchor);
                        if (hw_end == sv_off && hw_end > hw_start)
                        {
                            hw_end = sv_off + scnt;
                        }
                        else
                        {
                            if (hw_end > hw_start)
                            {
                                mat_binder.bind();
                                flush_static_hw_run(src, hw_start, hw_end, identity, model_loaded, psp_model, world_anchor);
                            }
                            hw_start = sv_off;
                            hw_end = sv_off + scnt;
                        }
                    }
                    if (hw_end > hw_start)
                    {
                        mat_binder.bind();
                        flush_static_hw_run(src, hw_start, hw_end, identity, model_loaded, psp_model, world_anchor);
                    }
                    continue;
                }

                size_t clip_batch_start = 0;
                size_t clip_batch_verts = 0;
                const bool time_clip = s_perf_sample || (s_render_profile && s_total_frames % 30u == 0);

                for (uint32_t si = 0; si < s_num; ++si)
                {
                    if (s_num > 1u && (si & 31u) == 0u)
                    {
                        uint32_t bn = s_num - si;
                        if (bn > 32u) bn = 32u;
                        classify_child_chunks_batch(&chunk_ctx, &ctbl->supers[s_base + si],
                                                    bn, mesh_masks, super_res);
                        if (mesh_radial_straddle)
                            filter_chunks_radial_xz(&ctbl->supers[s_base + si], bn,
                                                    s_cam_pos.x, s_cam_pos.z, radial_r_sq, super_res);
                    }
                    const uint32_t c_start = si * PSP_SUPER_CHUNKS;
                    uint32_t c_end = c_start + PSP_SUPER_CHUNKS;
                    if (c_end > c_num) c_end = c_num;
                    const uint32_t sv_off = c_start * PSP_CHUNK_VERTS;
                    if (sv_off >= aligned_v) break;
                    uint32_t scnt = aligned_v - sv_off;
                    const uint32_t max_scnt = (c_end - c_start) * PSP_CHUNK_VERTS;
                    if (scnt > max_scnt) scnt = max_scnt;
                    scnt -= (scnt % 3u);
                    if (scnt < 3) break;

                    unsigned s_masks = 0x3D3Fu;
                    const bool multi_child = (c_end - c_start) > 1u;
                    if (multi_child)
                    {
                        const PspMeshChunkBounds& sb = ctbl->supers[s_base + si];
                        int sres;
                        if (s_num > 1u)
                        {
                            sres = (int)super_res[si & 31u];
                        }
                        else if (mesh_guard_cls >= 0)
                        {
                            sres = (int)mesh_masks;
                        }
                        else
                        {
                            sres = classify_chunk_masked_packed(&chunk_ctx, &sb, mesh_masks);
                        }
                        if (sres < 0)
                        {
                            if (hw_end > hw_start)
                            {
                                mat_binder.bind();
                                flush_static_hw_run(src, hw_start, hw_end, identity, model_loaded, psp_model, world_anchor);
                            }
                            s_cur_stats.chunk_culled_tris += scnt / 3u;
                            s_cur_stats.culled++;
                            continue;
                        }
                        s_masks = (unsigned)sres;
                        if ((s_masks & 0xFF00u) == 0u)
                        {
                            if (__builtin_expect(s_csn_track_z, 0))
                                csn_track_static_chunk_cold(chunk_ctx.clip_pl[0], sb, src, sv_off, scnt, ltm, identity, world_anchor);
                            if (hw_end == sv_off && hw_end > hw_start)
                            {
                                hw_end = sv_off + scnt;
                            }
                            else
                            {
                                if (hw_end > hw_start)
                                {
                                    mat_binder.bind();
                                    flush_static_hw_run(src, hw_start, hw_end, identity, model_loaded, psp_model, world_anchor);
                                }
                                hw_start = sv_off;
                                hw_end = sv_off + scnt;
                            }
                            continue;
                        }
                    }

                    int16_t child_res[PSP_SUPER_CHUNKS];
                    const uint32_t child_cnt = c_end - c_start;
                    if (multi_child)
                    {
                        classify_child_chunks_batch(&chunk_ctx, &ctbl->chunks[c_base + c_start],
                                                    child_cnt, s_masks, child_res);
                        if (mesh_radial_straddle)
                        {
                            filter_chunks_radial_xz(&ctbl->chunks[c_base + c_start], child_cnt,
                                                    s_cam_pos.x, s_cam_pos.z, radial_r_sq, child_res);
                        }
                    }
                    else if (s_num > 1u)
                    {
                        child_res[0] = super_res[si & 31u];
                    }
                    else if (mesh_guard_cls >= 0)
                    {
                        child_res[0] = (int16_t)mesh_masks;
                    }
                    else
                    {
                        child_res[0] = (int16_t)classify_chunk_fast_simd4_packed(&chunk_ctx, &ctbl->chunks[c_base + c_start]);
                    }

                    for (uint32_t ci = c_start; ci < c_end; ++ci)
                    {
                        uint32_t v_off = ci * PSP_CHUNK_VERTS;
                        if (v_off >= aligned_v) break;
                        uint32_t cnt = aligned_v - v_off;
                        if (cnt > PSP_CHUNK_VERTS) cnt = PSP_CHUNK_VERTS;
                        cnt -= (cnt % 3u);
                        if (cnt < 3) break;

                        const int cres = (int)child_res[ci - c_start];
                        if (cres < 0)
                        {
                            if (hw_end > hw_start)
                            {
                                mat_binder.bind();
                                flush_static_hw_run(src, hw_start, hw_end, identity, model_loaded, psp_model, world_anchor);
                            }
                            s_cur_stats.chunk_culled_tris += cnt / 3u;
                            s_cur_stats.culled++;
                            continue;
                        }

                        const unsigned guard_mask = ((unsigned)cres >> 8) & 0x3Fu;
                        if (guard_mask == 0u)
                        {
                            if (__builtin_expect(s_csn_track_z, 0))
                                csn_track_static_chunk_cold(chunk_ctx.clip_pl[0], ctbl->chunks[c_base + ci],
                                                            src, v_off, cnt, ltm, identity, world_anchor);
                            if (hw_end == v_off && hw_end > hw_start)
                            {
                                hw_end = v_off + cnt;
                            }
                            else
                            {
                                if (hw_end > hw_start)
                                {
                                    mat_binder.bind();
                                    flush_static_hw_run(src, hw_start, hw_end, identity, model_loaded, psp_model, world_anchor);
                                }
                                hw_start = v_off;
                                hw_end = v_off + cnt;
                            }
                            continue;
                        }

                        if (__builtin_expect(s_csn_track_z, 0))
                            csn_track_static_range(src, v_off, cnt, ltm, identity, world_anchor);
                        if (src.is_v24())
                        {
                            psp_process_static_guard_chunk<PspGuVertex24>(
                                src, v_off, cnt, guard_mask, identity, ltm, local_guard, psp_model,
                                model_loaded, hw_start, hw_end, clip_batch_start, clip_batch_verts,
                                mat_binder, time_clip, guard_planes_use, fast_guard_planes_use, world_anchor);
                        }
                        else
                        {
                            psp_process_static_guard_chunk_v28(
                                src, v_off, cnt, guard_mask, identity, ltm, local_guard, psp_model,
                                model_loaded, hw_start, hw_end, clip_batch_start, clip_batch_verts,
                                mat_binder, time_clip);
                        }
                    }
                }
                if (hw_end > hw_start)
                {
                    mat_binder.bind();
                    flush_static_hw_run(src, hw_start, hw_end, identity, model_loaded, psp_model, world_anchor);
                }
                if (clip_batch_verts >= 3)
                {
                    mat_binder.bind();
                    flush_static_clip_batch(clip_batch_start, clip_batch_verts, identity, model_loaded, world_anchor);
                }
                continue;
            }
        }

        // Clipped fallback path (color modulation still applied on GE)
        draw_static_psp1_fallback_cold(src, e.vertex_count, ltm, identity, sphere_cls, mat_binder, model_loaded, world_anchor);
    }
    if (__builtin_expect(s_hw_mod_enabled, 0)) disable_hw_modulate();
}

RxPipeline* psp_rw_get_anim_uv_pipeline(void)
{
    return &s_anim_uv_pipeline;
}

static inline void ensure_gu_list_space(unsigned reserve_bytes)
{
    if (__builtin_expect(psp_ge_submit_near_full(reserve_bytes), 0))
    {
        flush_gu_midframe();
    }
}

static __attribute__((noinline, optimize("Os")))
void draw_static_geom_cpu_fallback(PspGeometryWrap* gw, const RwMatrix* ltm, bool identity)
{
    RpGeometry* geom = &gw->geom;
    if (!geom->morphTarget || !geom->morphTarget[0].verts || !geom->triangles ||
        geom->numTriangles <= 0 || geom->numVertices <= 0)
    {
        return;
    }
    const RwV3d* verts = geom->morphTarget[0].verts;
    const RwTexCoords* uvs = geom->texCoords[0];
    const RwRGBA* prelit = geom->preLitLum;
    const RwInt32 num_verts = geom->numVertices;
    const RwInt32 num_tris = geom->numTriangles;
    const RwInt32 num_mats = (geom->matList.materials && geom->matList.numMaterials > 0)
        ? geom->matList.numMaterials : 1;

    BfVertex* const tri_tmp = s_world_tri_tmp;
    for (RwInt32 mi = 0; mi < num_mats; ++mi)
    {
        RpMaterial* mat = (geom->matList.materials && mi < geom->matList.numMaterials)
            ? geom->matList.materials[mi] : NULL;
        RwTexture* tex = mat ? mat->texture : NULL;
        size_t batch_used = 0;
        bool bound = false;
        for (RwInt32 ti = 0; ti < num_tris; ++ti)
        {
            const RpTriangle& tri = geom->triangles[ti];
            const RwInt32 tmi = (tri.matIndex < num_mats) ? (RwInt32)tri.matIndex : 0;
            if (tmi != mi) continue;
            if (tri.vertIndex[0] >= (RwUInt16)num_verts ||
                tri.vertIndex[1] >= (RwUInt16)num_verts ||
                tri.vertIndex[2] >= (RwUInt16)num_verts)
            {
                continue;
            }
            if (!bound)
            {
                bind_psp_raster_fast(tex ? tex->raster : NULL, tex ? tex->filterAddressing : 0);
                set_hw_modulate(mat ? &mat->color : NULL);
                bound = true;
            }
            for (int c = 0; c < 3; ++c)
            {
                const RwUInt16 vi = tri.vertIndex[c];
                BfVertex& dv = tri_tmp[batch_used++];
                const RwV3d& sv = verts[vi];
                if (identity || !ltm)
                {
                    dv.x = sv.x; dv.y = sv.y; dv.z = sv.z;
                }
                else
                {
                    dv.x = sv.x * ltm->right.x + sv.y * ltm->up.x + sv.z * ltm->at.x + ltm->pos.x;
                    dv.y = sv.x * ltm->right.y + sv.y * ltm->up.y + sv.z * ltm->at.y + ltm->pos.y;
                    dv.z = sv.x * ltm->right.z + sv.y * ltm->up.z + sv.z * ltm->at.z + ltm->pos.z;
                }
                dv.u = uvs ? uvs[vi].u : 0.0f;
                dv.v = uvs ? uvs[vi].v : 0.0f;
                if (prelit)
                {
                    const RwRGBA& p = prelit[vi];
                    dv.color = (uint32_t)p.red | ((uint32_t)p.green << 8) |
                               ((uint32_t)p.blue << 16) | ((uint32_t)p.alpha << 24);
                }
                else
                {
                    dv.color = 0xFFFFFFFFu;
                }
            }
            if (batch_used >= 1536)
            {
                draw_world_triangles_clipped(tri_tmp, batch_used, true);
                batch_used = 0;
            }
        }
        if (batch_used > 0)
        {
            draw_world_triangles_clipped(tri_tmp, batch_used, true);
        }
    }
    if (__builtin_expect(s_hw_mod_enabled, 0)) disable_hw_modulate();
}

RpAtomic* psp_gu_render_env_atomic(RpAtomic* atomic, int pre_sphere_cls)
{
    if (!atomic || !atomic->geometry || !s_gu_initialized || !s_gu_list_open) return atomic;
    PspGeometryWrap* gw = (PspGeometryWrap*)atomic->geometry;
    if (gw->skin || atomic->pipeline == &s_anim_uv_pipeline)
        return psp_gu_render_atomic_ex(atomic, NULL, pre_sphere_cls);

    PspGuGeomData* gu = gw->psp_gu_data;
    if (!psp_gu_is_float_geom(gu) && !psp_gu_is_v6(gu))
        return atomic;

    int sphere_cls = 0;
    if (pre_sphere_cls == 1)
    {
        sphere_cls = 1;
        if (s_csn_track_z && atomic->worldBoundingSphere.radius > 0.0f)
            csn_track_world_sphere(atomic->worldBoundingSphere);
    }
    else if (pre_sphere_cls == 0)
    {
        if (s_clip_planes_valid && atomic->worldBoundingSphere.radius > 0.0f)
        {
            const RwSphere& world_sph = atomic->worldBoundingSphere;
            bool inside_guard = sphere_inside_distance_far(world_sph);
            if (inside_guard)
            {
                for (int pi = 0; pi < 6; ++pi)
                {
                    if (pi == 1) continue;
                    const BfPlane& gp = s_guard_planes[pi];
                    float d = gp.x * world_sph.center.x + gp.y * world_sph.center.y +
                              gp.z * world_sph.center.z + gp.d;
                    if (d < world_sph.radius) { inside_guard = false; break; }
                }
            }
            if (inside_guard)
            {
                sphere_cls = 1;
                if (s_csn_track_z) csn_track_world_sphere(world_sph);
            }
        }
    }
    else
    {
        return psp_gu_render_atomic_ex(atomic, NULL, pre_sphere_cls);
    }

    ensure_gu_list_space(32768u);
    draw_static_psp1_atomic(gw, gu, NULL, true, sphere_cls, NULL);
    return atomic;
}

void psp_gu_render_static_batch(PspGeometryWrap* gw, const RwSphere& world_sph, int pre_sphere_cls)
{
    if (!gu_is_main_cam_active() || !gw) return;
    PspGuGeomData* gu = gw->psp_gu_data;
    if (!psp_gu_is_float_geom(gu) && !psp_gu_is_v6(gu))
        return;

    int sphere_cls = 0;
    if (pre_sphere_cls == 1)
    {
        sphere_cls = 1;
        if (s_csn_track_z && world_sph.radius > 0.0f)
            csn_track_world_sphere(world_sph);
    }
    else if (pre_sphere_cls == 0 && s_clip_planes_valid && world_sph.radius > 0.0f)
    {
        bool inside_guard = sphere_inside_distance_far(world_sph);
        if (inside_guard)
        {
            for (int pi = 0; pi < 6; ++pi)
            {
                if (pi == 1) continue;
                const BfPlane& gp = s_guard_planes[pi];
                float d = gp.x * world_sph.center.x + gp.y * world_sph.center.y +
                          gp.z * world_sph.center.z + gp.d;
                if (d < world_sph.radius) { inside_guard = false; break; }
            }
        }
        if (inside_guard)
        {
            sphere_cls = 1;
            if (s_csn_track_z) csn_track_world_sphere(world_sph);
        }
    }

    ensure_gu_list_space(32768u);
    draw_static_psp1_atomic(gw, gu, NULL, true, sphere_cls, NULL);
}

void psp_gu_note_pvs_reject(void)
{
    ++s_cur_stats.pvs_rejects;
}

void psp_gu_note_simp_batch_draw(void)
{
    ++s_cur_stats.simp_batch_draws;
}

void psp_gu_draw_world_shadow_tris(const void* bf_verts, unsigned count,
                                   float minx, float miny, float minz,
                                   float maxx, float maxy, float maxz)
{
    if (!gu_is_main_cam_active() || !bf_verts || count < 3u) return;
    flush_pending_rs_raster();
    if (s_bound_unbacked_raster) return;
    ensure_gu_list_space(16384u);
    bool need_clip = s_clip_planes_valid;
    unsigned gmask = 0x3Du;
    if (need_clip && minx <= maxx && miny <= maxy && minz <= maxz)
    {
        unsigned cmask = 0u;
        const int ccls = classify_chunk_fast(
            s_fast_clip_planes, s_fast_guard_planes,
            (minx + maxx) * 0.5f, (miny + maxy) * 0.5f, (minz + maxz) * 0.5f,
            (maxx - minx) * 0.5f, (maxy - miny) * 0.5f, (maxz - minz) * 0.5f,
            cmask, gmask);
        if (ccls < 0) return;
        if (ccls == 1) need_clip = false;
    }
    draw_world_triangles_clipped_masked((const BfVertex*)bf_verts, (size_t)count, need_clip, gmask);
    ++s_cur_stats.im3d_draws;
}

__attribute__((noinline, cold, optimize("Os")))
static void replay_dual_pass_uv2(PspGeometryWrap* gw, const PspGuGeomData* gu,
                                 const RwMatrix* ltm, bool identity,
                                 RwTexture* override_tex, const PspDualPassRecorder& rec)
{
    RpGeometry* geom = &gw->geom;
    const uint8_t* base = (const uint8_t*)gu;
    const PspGuMeshEntry* entries = (const PspGuMeshEntry*)(base + 16);
    ScePspFMatrix4 psp_model;
    bool model_loaded = false;
    const float* const world_anchor = (identity && gw->has_world_anchor) ? gw->world_anchor : NULL;
    if (!identity && ltm)
    {
        psp_rwmat_to_cam_rel(*ltm, s_cam_pos, psp_model);
    }
    bind_psp_raster_fast(override_tex ? override_tex->raster : NULL,
                         override_tex ? override_tex->filterAddressing : 0);
    int last_mesh = -1;
    for (uint32_t i = 0; i < rec.op_count; ++i)
    {
        const PspDualPassOp& op = rec.ops[i];
        const PspGuMeshEntry& e = entries[op.mesh_idx];
        if ((int)op.mesh_idx != last_mesh)
        {
            RpMaterial* mat = (geom->matList.materials && e.material_index < (uint32_t)geom->matList.numMaterials)
                                  ? geom->matList.materials[e.material_index]
                                  : NULL;
            const RwRGBA* mcol = mat ? &mat->color : NULL;
            const bool mod_col = s_inst_mod.active || (mcol && (mcol->red != 255 || mcol->green != 255 || mcol->blue != 255 || mcol->alpha != 255));
            if (mod_col) set_hw_modulate(mcol);
            else disable_hw_modulate();
            last_mesh = (int)op.mesh_idx;
        }
        if (op.is_clip)
        {
            if (identity)
                ensure_static_world_model(world_anchor);
            else
                ensure_cam_origin_model();
            model_loaded = false;
            ensure_tex_uv_f32();
            sceGuDrawArray(GU_TRIANGLES,
                           GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_3D,
                           (int)op.count, NULL, s_clip_buf + op.first);
            note_tex_draw();
            s_cur_stats.draws++;
            s_cur_stats.submitted_tris += op.count / 3u;
        }
        else
        {
            PspStaticVertices src(base, e, op.mesh_idx);
            PspOrderedStripMesh offline_strip;
            if (s_ordered_strips_enabled && s_static_world_scope && identity && !gw->skin_morph_dynamic &&
                s_render_states[rwRENDERSTATESHADEMODE] != (void*)rwSHADEMODEFLAT)
            {
                if (psp_gu_offline_strip_mesh(base, e, offline_strip))
                    src.strip = &offline_strip;
                else if (gw->ordered_strips)
                    src.strip = &gw->ordered_strips->meshes()[op.mesh_idx];
            }
            if (identity)
            {
                ensure_static_world_model(world_anchor);
            }
            else if (!model_loaded)
            {
                safe_gu_set_model_matrix(&psp_model);
                s_model_state = PSP_MODEL_CUSTOM;
                model_loaded = true;
            }
            draw_static_elements(src + op.first, op.count);
        }
    }
    if (__builtin_expect(s_hw_mod_enabled, 0)) disable_hw_modulate();
}

__attribute__((noinline, cold))
static void render_static_uv_anim_cold(PspGeometryWrap* gw, const PspGuGeomData* gu,
                                       const RwMatrix* ltm, bool identity, int sphere_cls)
{
    const bool has_uv2_pass = (xFXanimUV2PTexture != NULL && xFXanimUV2PTexture->raster != NULL);
    const bool use_dual_rec = has_uv2_pass && !psp_gu_is_v6(gu);
    PspDualPassRecorder dual_rec;
    set_uv_xform(xFXanimUVRotMat0, xFXanimUVRotMat1, xFXanimUVTrans, xFXanimUVScale);
    s_cur_stats.anim_uv_draws++;
    if (use_dual_rec)
    {
        dual_rec.reset(s_cur_stats.midframe_flushes);
        s_dual_pass_rec = &dual_rec;
    }

    draw_static_psp1_atomic(gw, gu, ltm, identity, sphere_cls, NULL);
    if (use_dual_rec) s_dual_pass_rec = NULL;

    if (has_uv2_pass)
    {
        // Dual-pass UV animated overlay (water caustics / foam / secondary scroll)
        set_uv_xform(xFXanimUV2PRotMat0, xFXanimUV2PRotMat1, xFXanimUV2PTrans, xFXanimUV2PScale);
        sceGuDepthMask(GU_TRUE);
        sceGuEnable(GU_BLEND);
        sceGuBlendFunc(GU_ADD, GU_SRC_ALPHA, GU_ONE_MINUS_SRC_ALPHA, 0, 0);
        s_gu_blend_valid = false;
        if (use_dual_rec && !dual_rec.overflow && s_cur_stats.midframe_flushes == dual_rec.start_flushes)
        {
            if (dual_rec.op_count > 0)
                replay_dual_pass_uv2(gw, gu, ltm, identity, xFXanimUV2PTexture, dual_rec);
        }
        else
        {
            draw_static_psp1_atomic(gw, gu, ltm, identity, sphere_cls, xFXanimUV2PTexture);
        }
        s_gu_depth_mode = -1;
        apply_gu_depth_state();
        apply_blend_state();
    }
    reset_uv_xform();
}

static inline bool sphere_inside_static_guard(const RwSphere& world_sph, bool identity)
{
    // PSP GE GU_CLIP_PLANES clips far Z in hardware; only large world/env meshes
    // (or huge props >= 12m radius) benefit from CPU far-Z chunk subdivision.
    const bool need_cpu_far = identity || (world_sph.radius >= 12.0f);
    if (need_cpu_far && !sphere_inside_distance_far(world_sph)) return false;
    for (int pi = 0; pi < 6; ++pi)
    {
        if (pi == 1) continue; // PSP GE GU_CLIP_PLANES clips far Z in hardware
        const BfPlane& gp = s_guard_planes[pi];
        float d = gp.x * world_sph.center.x + gp.y * world_sph.center.y +
                  gp.z * world_sph.center.z + gp.d;
        if (d < world_sph.radius) return false;
    }
    return true;
}

__attribute__((noinline, cold, optimize("Os")))
static RpAtomic* render_frozen_2pass_cold(RpAtomic* atomic, const RwMatrix* ltm_override, int pre_sphere_cls)
{
    // Emulate PS2 GS AFAIL=FB_ONLY for mixed opaque+translucent frozen character textures
    // (b2_SW_frozen / b2_SB_frozen): Pass 1 writes opaque pixels (alpha>=200) to Z-buffer,
    // Pass 2 blends translucent ice shell & soft fringes (alpha<200) with ZWRITE=OFF.
    s_frozen_2pass_phase = 1u;
    sceGuAlphaFunc(GU_GEQUAL, 200, 0xFF);
    s_gu_blend_valid = false;
    apply_blend_state();
    psp_gu_render_atomic_ex(atomic, ltm_override, pre_sphere_cls);

    s_frozen_2pass_phase = 2u;
    sceGuAlphaFunc(GU_LESS, 200, 0xFF);
    sceGuDepthMask(GU_TRUE);
    s_gu_depth_mode = -1;
    s_gu_blend_valid = false;
    apply_blend_state();
    psp_gu_render_atomic_ex(atomic, ltm_override, pre_sphere_cls);

    s_frozen_2pass_phase = 0u;
    sceGuAlphaFunc(GU_GREATER, 0, 0xFF);
    s_gu_depth_mode = -1;
    apply_gu_depth_state();
    s_gu_blend_valid = false;
    apply_blend_state();
    return atomic;
}

RpAtomic* psp_gu_render_atomic_ex(RpAtomic* atomic, const RwMatrix* ltm_override, int pre_sphere_cls)
{
    if (!gu_is_main_cam_active() || !atomic || !atomic->geometry) return atomic;
    if (!(atomic->object.object.flags & rpATOMICRENDER)) return atomic;
    ensure_gu_list_space(32768u);

    PspGeometryWrap* gw = (PspGeometryWrap*)atomic->geometry;
    if (__builtin_expect(gw->frozen_2pass != 0u &&
                         s_frozen_2pass_phase == 0u &&
                         s_render_states[rwRENDERSTATEZWRITEENABLE] != NULL, 0))
    {
        return render_frozen_2pass_cold(atomic, ltm_override, pre_sphere_cls);
    }

    const RwMatrix* ltm = ltm_override;
    if (!ltm)
    {
        RwFrame* frame = (RwFrame*)atomic->object.object.parent;
        ltm = frame ? &frame->ltm : NULL;
    }
    const bool is_uv_anim = (atomic->pipeline != NULL && atomic->pipeline == &s_anim_uv_pipeline);

    // Skinned geometry path (characters, NPCs, animated props)
    RpHAnimHierarchy* skin_hier = gw->skin ? gu_get_atomic_hierarchy(atomic) : NULL;
    if (gw->skin && skin_hier)
    {
        // The player can render translucent materials in the opaque pass.
        // An untextured material such as Sandy's helmet still needs blending.
        void* previous_alpha = s_render_states[rwRENDERSTATEVERTEXALPHAENABLE];
        if (!previous_alpha)
        {
            if (s_inst_mod.active && s_inst_mod.has_alpha && s_inst_mod.alpha < 255u)
            {
                psp_gu_render_state_set(rwRENDERSTATEVERTEXALPHAENABLE, (void*)TRUE);
            }
            else
            {
                const RpMaterialList& materials = atomic->geometry->matList;
                for (RwInt32 i = 0; i < materials.numMaterials; ++i)
                {
                    const RpMaterial* mat = materials.materials[i];
                    if (mat && mat->color.alpha < 255)
                    {
                        psp_gu_render_state_set(rwRENDERSTATEVERTEXALPHAENABLE, (void*)TRUE);
                        break;
                    }
                }
            }
        }
        const bool has_uva_off = (gw->uva_offset_mode == 1u);
        if (is_uv_anim)
        {
            if (has_uva_off)
            {
                const float tr[2] = { xFXanimUVTrans[0] + gw->uva_u_off, xFXanimUVTrans[1] + gw->uva_v_off };
                set_uv_xform(xFXanimUVRotMat0, xFXanimUVRotMat1, tr, xFXanimUVScale);
            }
            else
            {
                set_uv_xform(xFXanimUVRotMat0, xFXanimUVRotMat1, xFXanimUVTrans, xFXanimUVScale);
            }
            s_cur_stats.anim_uv_draws++;
        }
        else if (__builtin_expect(has_uva_off, 0))
        {
            static const float kId0[2] = { 1.0f, 0.0f };
            static const float kId1[2] = { 0.0f, 1.0f };
            static const float kS1[2]  = { 1.0f, 1.0f };
            const float tr[2] = { gw->uva_u_off, gw->uva_v_off };
            set_uv_xform(kId0, kId1, tr, kS1);
        }
        render_skinned_atomic(atomic, gw, ltm, skin_hier, pre_sphere_cls);
        if (s_render_states[rwRENDERSTATEVERTEXALPHAENABLE] != previous_alpha)
            psp_gu_render_state_set(rwRENDERSTATEVERTEXALPHAENABLE, previous_alpha);
        if (is_uv_anim || has_uva_off) reset_uv_xform();
        return atomic;
    }

    // C6: Static/rigid geometries mutated via RpGeometryUnlock (UV anim, Boss SB1 arm morphs)
    // read live geom->morphTarget[0].verts / texCoords[0] instead of the immutable PSP1 blob.
    if (__builtin_expect(gw->skin_morph_dynamic != 0, 0))
    {
        const bool identity = is_identity_rwmat(ltm);
        if (is_uv_anim)
        {
            set_uv_xform(xFXanimUVRotMat0, xFXanimUVRotMat1, xFXanimUVTrans, xFXanimUVScale);
            s_cur_stats.anim_uv_draws++;
        }
        draw_static_geom_cpu_fallback(gw, ltm, identity);
        if (is_uv_anim) reset_uv_xform();
        return atomic;
    }

    // Static / rigid PSP1 pre-aligned GU vertex arrays
    PspGuGeomData* gu = gw->psp_gu_data;
    if (!psp_gu_is_float_geom(gu) && !psp_gu_is_v6(gu))
    {
        return atomic;
    }

    const bool identity = is_identity_rwmat(ltm);

    // Coarse bounding sphere test against 6 frustum planes
    int sphere_cls = 0; // 0 = intersect (clip), 1 = inside (fast-path)
    if (pre_sphere_cls >= 1)
    {
        sphere_cls = 1;
        if (s_csn_track_z && atomic->worldBoundingSphere.radius > 0.0f)
        {
            csn_track_world_sphere(atomic->worldBoundingSphere);
        }
    }
    else if (pre_sphere_cls == 0)
    {
        if (s_clip_planes_valid && atomic->worldBoundingSphere.radius > 0.0f &&
            sphere_inside_static_guard(atomic->worldBoundingSphere, identity))
        {
            sphere_cls = 1;
            if (s_csn_track_z) csn_track_world_sphere(atomic->worldBoundingSphere);
        }
    }
    else if (s_active_cam && atomic->boundingSphere.radius > 0.0f)
    {
        RwSphere world_sph = atomic->boundingSphere;
        if (!identity && ltm)
        {
            RwV3d c = world_sph.center;
            world_sph.center.x = c.x * ltm->right.x + c.y * ltm->up.x + c.z * ltm->at.x + ltm->pos.x;
            world_sph.center.y = c.x * ltm->right.y + c.y * ltm->up.y + c.z * ltm->at.y + ltm->pos.y;
            world_sph.center.z = c.x * ltm->right.z + c.y * ltm->up.z + c.z * ltm->at.z + ltm->pos.z;
            float sx2 = ltm->right.x * ltm->right.x + ltm->right.y * ltm->right.y + ltm->right.z * ltm->right.z;
            float sy2 = ltm->up.x * ltm->up.x + ltm->up.y * ltm->up.y + ltm->up.z * ltm->up.z;
            float sz2 = ltm->at.x * ltm->at.x + ltm->at.y * ltm->at.y + ltm->at.z * ltm->at.z;
            float smax2 = sx2 > sy2 ? (sx2 > sz2 ? sx2 : sz2) : (sy2 > sz2 ? sy2 : sz2);
            if (smax2 > 0.0f && fabsf(smax2 - 1.0f) > 1e-3f) world_sph.radius *= sqrtf(smax2);
        }
        RwFrustumTestResult fr = RwCameraFrustumTestSphere(s_active_cam, &world_sph);
        if (fr == rwSPHEREOUTSIDE)
        {
            s_cur_stats.culled++;
            return atomic;
        }
        sphere_cls = (fr == rwSPHEREINSIDE) ? 1 : 0;
        if (sphere_cls == 0 && s_clip_planes_valid && sphere_inside_static_guard(world_sph, identity))
        {
            sphere_cls = 1;
        }
        if (sphere_cls == 1 && s_csn_track_z)
        {
            csn_track_world_sphere(world_sph);
        }
    }

    if (__builtin_expect(is_uv_anim, 0))
    {
        render_static_uv_anim_cold(gw, gu, ltm, identity, sphere_cls);
        return atomic;
    }

    if (__builtin_expect(gw->uva_offset_mode == 1u, 0))
    {
        static const float kId0[2] = { 1.0f, 0.0f };
        static const float kId1[2] = { 0.0f, 1.0f };
        static const float kS1[2]  = { 1.0f, 1.0f };
        const float tr[2] = { gw->uva_u_off, gw->uva_v_off };
        set_uv_xform(kId0, kId1, tr, kS1);
        draw_static_psp1_atomic(gw, gu, ltm, identity, sphere_cls, NULL);
        reset_uv_xform();
        return atomic;
    }

    draw_static_psp1_atomic(gw, gu, ltm, identity, sphere_cls, NULL);
    return atomic;
}

RpAtomic* AtomicDefaultRenderCallBack(RpAtomic* atomic)
{
    return psp_gu_render_atomic_ex(atomic, NULL, -1);
}

// ============================================================================
// Pure Decorative Animated SIMP Prop Baked Pose Cache (seaWLong, etc.)
// ============================================================================
extern "C" void psp_eval_skb_hier(RpAtomic* atomic, const void* anim, float t_phase,
                                  uint32_t num_bones, uint32_t eval_flags, RwMatrixTag* out_hier);

static bool ambient_eval_phase_hier(RpAtomic* atomic, const void* anim, float t_phase,
                                    uint32_t num_bones, uint32_t eval_flags, RwMatrix* out_hier)
{
    if (!atomic || !anim || !out_hier || num_bones == 0u || num_bones > PSP_AMB_MAX_BONES)
        return false;
    psp_eval_skb_hier(atomic, anim, t_phase, num_bones, eval_flags, out_hier);
    return true;
}

extern "C" int psp_ambient_pose_prepare_ex(void* minst, RpAtomic* atomic, void* anim_ptr,
                                           float anim_time, float duration, int single_pose,
                                           int eval_flags)
{
    if (!s_gu_initialized || !minst || !atomic || !atomic->geometry || !anim_ptr)
        return 0;
    if (!(duration > 0.05f)) return 0;
    const PspGeometryWrap* gw = (const PspGeometryWrap*)atomic->geometry;
    if (!gw->skin || !gw->skin_cache_ready || gw->skin_morph_dynamic) return 0;
    if (gw->skin_hw_compact != 3u || gw->skin_hw_batch_count != 1u ||
        !gw->skin_hw_batches || !gw->skin_hw_batch_verts)
        return 0;
    const PspBakedSkinHeader* bh = (const PspBakedSkinHeader*)gw->psp_baked_skin;
    if (!bh || bh->version != PSP_BAKED_SKIN_VERSION_Q16) return 0;
    const PspSkinHwBatch& batch = gw->skin_hw_batches[0];
    const uint32_t num_bones = (uint32_t)gw->skin->numBones;
    if (num_bones == 0u || num_bones > PSP_AMB_MAX_BONES) return 0;
    if (batch.vertex_count == 0u || batch.vertex_count > PSP_AMB_MAX_VERTS) return 0;
    if (batch.bone_count == 0u || batch.bone_count > PSP_AMB_MAX_BONES) return 0;
    if (batch.material >= (uint32_t)gw->geom.matList.numMaterials) return 0;
    // Verify SKB1 header (magic='1BKS' LE, BoneCount == num_bones, TimeCount >= 2).
    const uint32_t skb_magic = *(const uint32_t*)anim_ptr;
    const uint16_t skb_bc = *((const uint16_t*)anim_ptr + 4);
    const uint16_t skb_tc = *((const uint16_t*)anim_ptr + 5);
    if (skb_magic != 0x31424B53u || skb_bc != num_bones || skb_tc < 2u) return 0;

    const uint8_t is_strip = (bh->reserved[0] & PSP_BAKED_SKIN_FLAG_STRIP) ? 1u : 0u;
    const uint16_t* indices = (const uint16_t*)((const uint8_t*)gw->skin_hw_batch_verts + batch.index_offset);
    const uint8_t max_phases = single_pose ? 1u : (uint8_t)PSP_AMB_MAX_PHASES;
    const uint8_t ef = (eval_flags & 2) ? 2u : 0u;
    const int arch_idx = s_ambient_pose_cache.find_or_register(
        atomic, anim_ptr, duration,
        batch.vertex_count, batch.count, num_bones,
        is_strip, (uint8_t)batch.material, indices, platform_allocate, max_phases, ef);
    if (arch_idx < 0) return 0;
    const int phase_idx = single_pose ? 0 : psp_ambient_pose_phase_idx(anim_time, duration);
    s_ambient_pose_cache.bind_pending(minst, atomic, s_total_frames, arch_idx, phase_idx);
    return 1;
}

extern "C" int psp_ambient_pose_prepare(void* minst, RpAtomic* atomic, void* anim_ptr,
                                        float anim_time, float duration)
{
    return psp_ambient_pose_prepare_ex(minst, atomic, anim_ptr, anim_time, duration, 0, 0);
}

extern "C" int psp_ambient_pose_try_render(void* minst, RpAtomic* orig_atomic, RpAtomic* bucket_atomic,
                                           RwMatrixTag* mat, int pre_cls)
{
    if (s_ambient_pose_cache.arch_count == 0u || !s_gu_initialized ||
        !gu_is_main_cam_active() || !minst || !orig_atomic || !mat)
        return 0;
    const PspAmbientPendingEntry* pe =
        s_ambient_pose_cache.lookup_pending(minst, orig_atomic, s_total_frames);
    if (!pe) return 0;
    PspAmbientArchSlot& arch = s_ambient_pose_cache.arch[pe->arch_idx];
    const uint32_t phase = (uint32_t)pe->phase_idx;

    RpAtomic* draw_atomic = bucket_atomic ? bucket_atomic : orig_atomic;
    if (!draw_atomic || !draw_atomic->geometry) return 0;
    PspGeometryWrap* gw = (PspGeometryWrap*)draw_atomic->geometry;
    if (!gw->skin || !gw->skin_cache_ready || gw->skin_morph_dynamic ||
        gw->skin_hw_compact != 3u || gw->skin_hw_batch_count != 1u ||
        !gw->skin_hw_batches || !gw->skin_hw_batch_verts)
        return 0;

    // If not proven inside guardband (pre_cls <= 0), compute world sphere directly from
    // draw_atomic->boundingSphere and *mat so shared orig_atomic->worldBoundingSphere is never stale.
    // When pre_cls < 0 (opaque bucket), also perform full frustum + draw-distance cull first!
    int eff_cls = pre_cls;
    if (eff_cls <= 0 && draw_atomic->boundingSphere.radius > 0.0f)
    {
        const RwSphere& ls = draw_atomic->boundingSphere;
        RwSphere ws;
        ws.center.x = ls.center.x * mat->right.x + ls.center.y * mat->up.x + ls.center.z * mat->at.x + mat->pos.x;
        ws.center.y = ls.center.x * mat->right.y + ls.center.y * mat->up.y + ls.center.z * mat->at.y + mat->pos.y;
        ws.center.z = ls.center.x * mat->right.z + ls.center.y * mat->up.z + ls.center.z * mat->at.z + mat->pos.z;
        float lr = ls.radius;
        if (!is_identity_rwmat(mat))
        {
            const float sx2 = mat->right.x * mat->right.x + mat->right.y * mat->right.y + mat->right.z * mat->right.z;
            const float sy2 = mat->up.x * mat->up.x + mat->up.y * mat->up.y + mat->up.z * mat->up.z;
            const float sz2 = mat->at.x * mat->at.x + mat->at.y * mat->at.y + mat->at.z * mat->at.z;
            const float smax2 = sx2 > sy2 ? (sx2 > sz2 ? sx2 : sz2) : (sy2 > sz2 ? sy2 : sz2);
            if (smax2 > 0.0f && fabsf(smax2 - 1.0f) > 1e-3f) lr *= sqrtf(smax2);
        }
        ws.radius = lr;
        if (eff_cls < 0 && s_active_cam)
        {
            const RwFrustumTestResult fr = RwCameraFrustumTestSphere(s_active_cam, &ws);
            if (fr == rwSPHEREOUTSIDE)
            {
                ++s_cur_stats.culled;
                return 1; // Culled cleanly without bone eval or draw!
            }
            if (fr == rwSPHEREINSIDE)
                eff_cls = 1;
        }
        if (eff_cls <= 0 && s_clip_planes_valid)
        {
            const float rad = lr * 1.25f + 0.25f;
            bool inside = true;
            for (int pi = 0; pi < 6; ++pi)
            {
                if (pi == 1) continue;
                const BfPlane& gp = s_guard_planes[pi];
                if (gp.x * ws.center.x + gp.y * ws.center.y + gp.z * ws.center.z + gp.d < rad)
                {
                    inside = false;
                    break;
                }
            }
            if (inside) eff_cls = 1;
        }
    }
    if (eff_cls != 1)
    {
        const float t_exact = psp_ambient_pose_phase_time((int)phase, arch.duration, arch.num_phases);
        ambient_eval_phase_hier(orig_atomic, arch.anim, t_exact, arch.num_bones, arch.eval_flags, mat + 1);
        return 0;
    }

    // Lazily bake quantized pose (pure scalar FPU, zero VFPU in render path).
    PspAmbientPoseVert20* pose_verts = arch.pool + (size_t)phase * arch.vert_count;
    const uint64_t bit = 1ULL << phase;
    if ((arch.baked_mask & bit) == 0ULL)
    {
        RwMatrix hier_tmp[PSP_AMB_MAX_BONES];
        const float t_phase = psp_ambient_pose_phase_time((int)phase, arch.duration, arch.num_phases);
        if (!ambient_eval_phase_hier(orig_atomic, arch.anim, t_phase, arch.num_bones, arch.eval_flags, hier_tmp))
            return 0;
        const RwMatrix* inv_binds = gw->skin->skinToBoneMatrices;
        const ScePspFMatrix4* inv_psp = (const ScePspFMatrix4*)gw->skin_inv_binds_psp;
        float bone_mats[PSP_AMB_MAX_BONES * 16];
        for (uint32_t b = 0u; b < arch.num_bones; ++b)
        {
            float bm[16];
            if (inv_psp)
                psp_scalar_xmat4x3_mul(bm, (const float*)&inv_psp[b], (const float*)&hier_tmp[b]);
            else
                psp_scalar_xmat4x3_mul(bm, (const float*)&inv_binds[b], (const float*)&hier_tmp[b]);
            bm[3] = 0.0f; bm[7] = 0.0f; bm[11] = 0.0f; bm[15] = 1.0f;
            memcpy(bone_mats + b * 16u, bm, sizeof(bm));
        }
        psp_ambient_pose_bake_q16_batch(
            pose_verts, (const uint8_t*)gw->skin_hw_batch_verts,
            gw->skin_hw_batches[0], bone_mats, arch.num_bones);
        sceKernelDcacheWritebackRange(
            pose_verts, (unsigned)(arch.vert_count * sizeof(PspAmbientPoseVert20)));
        arch.baked_mask |= bit;
        ++s_ambient_pose_cache.bakes;
    }

    ensure_gu_list_space(1024u);
    if (!is_identity_rwmat(mat))
    {
        ScePspFMatrix4 psp_model __attribute__((aligned(16)));
        psp_rwmat_to_cam_rel(*mat, s_cam_pos, psp_model);
        safe_gu_set_model_matrix(&psp_model);
        s_model_state = PSP_MODEL_CUSTOM;
    }
    else
    {
        ensure_world_model();
    }
    set_gu_tex_q16(true);
    RpMaterial* rmat = (draw_atomic->geometry->matList.materials &&
                        arch.material < (uint32_t)draw_atomic->geometry->matList.numMaterials)
                       ? draw_atomic->geometry->matList.materials[arch.material]
                       : NULL;
    RwTexture* tex = rmat ? rmat->texture : NULL;
    const RwRGBA* mcol = rmat ? &rmat->color : NULL;
    const bool white_mat = !mcol ||
        (mcol->red == 255 && mcol->green == 255 && mcol->blue == 255 && mcol->alpha == 255);
    const bool fast_mat_hit =
        tex && tex->raster != NULL &&
        s_tex_enabled && !s_rs_raster_dirty && s_bound_filter_valid &&
        tex->raster == s_bound_raster &&
        tex->filterAddressing == s_bound_filter_addr &&
        tex->raster->palette == s_bound_palette &&
        white_mat && !s_inst_mod.active && !s_hw_mod_enabled;
    if (!fast_mat_hit)
    {
        bind_psp_raster_fast(tex ? tex->raster : NULL, tex ? tex->filterAddressing : 0);
        set_hw_modulate(mcol);
    }
    const int prim = arch.is_strip ? GU_TRIANGLE_STRIP : GU_TRIANGLES;
    const int vtype = GU_TEXTURE_16BIT | GU_COLOR_5551 | GU_VERTEX_32BITF |
                      GU_INDEX_16BIT | GU_TRANSFORM_3D;
    sceGuDrawArray(prim, vtype, (int)arch.idx_count, arch.indices, pose_verts);
    note_tex_draw();
    if (__builtin_expect(s_hw_mod_enabled, 0)) disable_hw_modulate();
    s_cur_stats.draws++;
    s_cur_stats.submitted_tris += arch.is_strip
        ? (arch.idx_count >= 2u ? arch.idx_count - 2u : 0u)
        : (arch.idx_count / 3u);
    ++s_ambient_pose_cache.draws;
    return 1;
}

extern "C" void psp_ambient_pose_ensure_bones(void* minst, RpAtomic* orig_atomic, RwMatrixTag* mat)
{
    if (!minst || !orig_atomic || !mat || s_ambient_pose_cache.arch_count == 0u) return;
    const PspAmbientPendingEntry* pe =
        s_ambient_pose_cache.lookup_pending(minst, orig_atomic, s_total_frames);
    if (!pe) return;
    const PspAmbientArchSlot& arch = s_ambient_pose_cache.arch[pe->arch_idx];
    const float t_exact = psp_ambient_pose_phase_time((int)pe->phase_idx, arch.duration, arch.num_phases);
    ambient_eval_phase_hier(orig_atomic, arch.anim, t_exact, arch.num_bones, arch.eval_flags, mat + 1);
}

// ============================================================================
// Pause Menu 3D Background Frame Cache (eGameMode_Pause, 272 KiB lazy DDR)
// ============================================================================
static bool pause_cam_equal(const float a[16], const float b[16])
{
    for (int i = 0; i < 16; ++i)
    {
        if ((i & 3) == 3) continue;
        if (fabsf(a[i] - b[i]) > 1e-4f) return false;
    }
    return true;
}

extern "C" void psp_gu_pause_cache_release(void)
{
    if (s_pause_blits || s_pause_caps)
    {
        platform_log("PauseCache: blits=%u caps=%u",
                     (unsigned)s_pause_blits, (unsigned)s_pause_caps);
        s_pause_blits = 0u;
        s_pause_caps = 0u;
    }
    s_pause_valid = false;
    s_pause_scene = NULL;
    if (s_pause_raw)
    {
        sync_async_ge_early();
        platform_free(s_pause_raw);
        s_pause_raw = NULL;
        s_pause_buf = NULL;
    }
}

extern "C" int psp_gu_pause_cache_try_blit(const void* scene_ptr, const float* cam_mat16, int qm_open)
{
    // Note: s_screen_draw_buffer is a VRAM offset where buffer 0 == 0x0 (NULL), so do NOT test !s_screen_draw_buffer.
    if (!s_gu_initialized || !s_gu_list_open || qm_open || !scene_ptr || !cam_mat16 ||
        s_rtt_raster != NULL || platform_power_suspended())
    {
        s_pause_valid = false;
        return 0;
    }
    const unsigned rg = platform_resume_generation();
    if (!s_pause_valid || !s_pause_buf || s_pause_scene != scene_ptr ||
        s_pause_resume_gen != rg || s_pause_dd != s_draw_distance.configured ||
        !pause_cam_equal(s_pause_cam, cam_mat16))
    {
        return 0;
    }
    ensure_gu_list_space(1024u);
    uint8_t* fb_abs = (uint8_t*)sceGeEdramGetAddr() + ((uintptr_t)s_screen_draw_buffer & 0x00FFFFFFu);
    sceGuCopyImage(GU_PSM_5650, 0, 0, PSP_SCR_WIDTH, PSP_SCR_HEIGHT, PSP_BUF_STRIDE,
                   s_pause_buf, 0, 0, PSP_BUF_STRIDE, fb_abs);
    sceGuTexSync();
    ++s_pause_blits;
    return 1;
}

extern "C" void psp_gu_pause_cache_capture(const void* scene_ptr, const float* cam_mat16)
{
    if (!s_gu_initialized || !s_gu_list_open || !scene_ptr || !cam_mat16 ||
        s_rtt_raster != NULL || platform_power_suspended())
    {
        s_pause_valid = false;
        return;
    }
    if (!s_pause_raw)
    {
        s_pause_raw = (uint8_t*)platform_allocate((size_t)kPauseBufBytes + 64u);
        if (!s_pause_raw) return;
        s_pause_buf = (uint8_t*)(((uintptr_t)s_pause_raw + 63u) & ~(uintptr_t)63u);
        sceKernelDcacheWritebackInvalidateRange(s_pause_buf, kPauseBufBytes);
    }
    ensure_gu_list_space(1024u);
    uint8_t* fb_abs = (uint8_t*)sceGeEdramGetAddr() + ((uintptr_t)s_screen_draw_buffer & 0x00FFFFFFu);
    sceGuCopyImage(GU_PSM_5650, 0, 0, PSP_SCR_WIDTH, PSP_SCR_HEIGHT, PSP_BUF_STRIDE,
                   fb_abs, 0, 0, PSP_BUF_STRIDE, s_pause_buf);
    sceGuTexSync();
    s_pause_scene = scene_ptr;
    memcpy(s_pause_cam, cam_mat16, sizeof(s_pause_cam));
    s_pause_dd = s_draw_distance.configured;
    s_pause_resume_gen = platform_resume_generation();
    s_pause_valid = true;
    ++s_pause_caps;
}

// ============================================================================
// Immediate Mode 2D (HUD, menus, fonts, loading screens)
// ============================================================================
static int rw_prim_to_gu(RwPrimitiveType prim)
{
    switch (prim)
    {
    case rwPRIMTYPELINELIST: return GU_LINES;
    case rwPRIMTYPEPOLYLINE: return GU_LINE_STRIP;
    case rwPRIMTYPETRILIST:  return GU_TRIANGLES;
    case rwPRIMTYPETRISTRIP: return GU_TRIANGLE_STRIP;
    case rwPRIMTYPETRIFAN:   return GU_TRIANGLE_FAN;
    default:                 return GU_TRIANGLES;
    }
}

RwBool psp_gu_im2d_render_primitive(RwPrimitiveType primType, RwIm2DVertex* vertices, RwInt32 numVertices)
{
    if (!gu_is_main_cam_active() || !vertices || numVertices <= 0 || !s_im_buf) return TRUE;
    flush_pending_rs_raster();
    if (s_bound_unbacked_raster) return TRUE;
    if (numVertices > IM_SCRATCH_VERTS) numVertices = IM_SCRATCH_VERTS;

    ensure_gu_list_space(512u);
    ensure_im_space((size_t)numVertices);
    PspIm2DVertexGu* dst = s_im_buf + s_im_used;

    float sx = (float)s_target_width / (s_cam_width > 1.0f ? s_cam_width : 640.0f);
    float sy = (float)s_target_height / (s_cam_height > 1.0f ? s_cam_height : 480.0f);

    float tw = (s_bound_raster && s_bound_raster->width > 0) ? (float)s_bound_raster->width : 1.0f;
    float th = (s_bound_raster && s_bound_raster->height > 0) ? (float)s_bound_raster->height : 1.0f;

    for (RwInt32 i = 0; i < numVertices; ++i)
    {
        const RwIm2DVertex& v = vertices[i];
        dst[i].u = v.u * tw;
        dst[i].v = v.v * th;
        dst[i].color = (uint32_t)v.emissiveColor.red |
                       ((uint32_t)v.emissiveColor.green << 8) |
                       ((uint32_t)v.emissiveColor.blue << 16) |
                       ((uint32_t)v.emissiveColor.alpha << 24);
        dst[i].x = v.x * sx;
        dst[i].y = v.y * sy;
        dst[i].z = 0.0f;
    }
    const psp_cache::GeReadView<PspIm2DVertexGu> published = psp_cache::publish(dst, (size_t)numVertices);

    sceGuDrawArray(rw_prim_to_gu(primType),
                   GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_2D,
                   numVertices, NULL, published.data());
    note_tex_draw();
    s_im_used += (size_t)numVertices;
    s_cur_stats.im2d_draws++;
    return TRUE;
}

RwBool psp_gu_im2d_render_indexed_primitive(RwPrimitiveType primType, RwIm2DVertex* vertices, RwInt32 numVertices,
                                            RwImVertexIndex* indices, RwInt32 numIndices)
{
    if (!gu_is_main_cam_active() || !vertices || !indices || numVertices <= 0 || numIndices <= 0 || !s_im_buf) return TRUE;
    flush_pending_rs_raster();
    if (s_bound_unbacked_raster) return TRUE;
    if (numIndices > IM_SCRATCH_VERTS) numIndices = IM_SCRATCH_VERTS;

    ensure_gu_list_space(512u);
    ensure_im_space((size_t)numIndices);
    PspIm2DVertexGu* dst = s_im_buf + s_im_used;

    float sx = (float)s_target_width / (s_cam_width > 1.0f ? s_cam_width : 640.0f);
    float sy = (float)s_target_height / (s_cam_height > 1.0f ? s_cam_height : 480.0f);
    float tw = (s_bound_raster && s_bound_raster->width > 0) ? (float)s_bound_raster->width : 1.0f;
    float th = (s_bound_raster && s_bound_raster->height > 0) ? (float)s_bound_raster->height : 1.0f;

    for (RwInt32 i = 0; i < numIndices; ++i)
    {
        RwImVertexIndex idx = indices[i];
        if ((RwInt32)idx >= numVertices) idx = 0;
        const RwIm2DVertex& v = vertices[idx];
        dst[i].u = v.u * tw;
        dst[i].v = v.v * th;
        dst[i].color = (uint32_t)v.emissiveColor.red |
                       ((uint32_t)v.emissiveColor.green << 8) |
                       ((uint32_t)v.emissiveColor.blue << 16) |
                       ((uint32_t)v.emissiveColor.alpha << 24);
        dst[i].x = v.x * sx;
        dst[i].y = v.y * sy;
        dst[i].z = 0.0f;
    }
    const psp_cache::GeReadView<PspIm2DVertexGu> published = psp_cache::publish(dst, (size_t)numIndices);

    sceGuDrawArray(rw_prim_to_gu(primType),
                   GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_2D,
                   numIndices, NULL, published.data());
    note_tex_draw();
    s_im_used += (size_t)numIndices;
    s_cur_stats.im2d_draws++;
    return TRUE;
}

RwBool RwIm2DRenderPrimitive(RwPrimitiveType primType, RwIm2DVertex* vertices, RwInt32 numVertices)
{
    return psp_gu_im2d_render_primitive(primType, vertices, numVertices);
}

RwBool RwIm2DRenderIndexedPrimitive(RwPrimitiveType primType, RwIm2DVertex* vertices, RwInt32 numVertices,
                                    RwImVertexIndex* indices, RwInt32 numIndices)
{
    return psp_gu_im2d_render_indexed_primitive(primType, vertices, numVertices, indices, numIndices);
}

// ============================================================================
// Immediate Mode 3D (particles, streaks, effects)
extern "C" int psp_gu_draw_indexed_sprites(const RwIm3DVertex* vertices, unsigned count)
{
    enum { MAX_VERTICES = 480 };
    if (!s_indexed_sprites_enabled || !gu_is_main_cam_active() || s_rtt_raster ||
        !s_clip_planes_valid || !vertices ||
        count == 0 || count > MAX_VERTICES || (count % 4) != 0)
        return 0;
    flush_pending_rs_raster();
    if (s_bound_unbacked_raster) return 0;

    float minx = vertices[0].x, miny = vertices[0].y, minz = vertices[0].z;
    float maxx = minx, maxy = miny, maxz = minz;
    for (unsigned i = 1; i < count; ++i)
    {
        const RwIm3DVertex& v = vertices[i];
        if (v.x < minx) minx = v.x;
        if (v.x > maxx) maxx = v.x;
        if (v.y < miny) miny = v.y;
        if (v.y > maxy) maxy = v.y;
        if (v.z < minz) minz = v.z;
        if (v.z > maxz) maxz = v.z;
    }

    unsigned clip_mask = 0, guard_mask = 0;
    const int cls = classify_chunk_fast(s_fast_clip_planes, s_fast_guard_planes,
                            (minx + maxx) * 0.5f, (miny + maxy) * 0.5f, (minz + maxz) * 0.5f,
                            (maxx - minx) * 0.5f, (maxy - miny) * 0.5f, (maxz - minz) * 0.5f,
                            clip_mask, guard_mask);
    if (cls < 0)
        return 1;
    if (cls != 1)
        return 0;

    // Same winding, atlas coordinates and blend order as the expanded strip
    // in the Sprite renderer. This list stays live for all pending GE draws.
    static uint16_t indices[MAX_VERTICES / 4 * 6] __attribute__((aligned(64)));
    static bool indices_ready;
    if (!indices_ready)
    {
        for (unsigned i = 0, v = 0; v < MAX_VERTICES; i += 6, v += 4)
        {
            indices[i] = v;
            indices[i + 1] = v + 1;
            indices[i + 2] = v + 2;
            indices[i + 3] = v + 3;
            indices[i + 4] = v;
            indices[i + 5] = v + 1;
        }
        sceKernelDcacheWritebackRange(indices, sizeof(indices));
        indices_ready = true;
    }

    ensure_clip_space(count);
    BfVertex* dst = s_clip_buf + s_clip_used;
    for (unsigned i = 0; i < count; ++i)
    {
        const RwIm3DVertex& v = vertices[i];
        BfVertex& out = dst[i];
        out.u = v.u;
        out.v = v.v;
        out.color = (uint32_t)v.r | ((uint32_t)v.g << 8) | ((uint32_t)v.b << 16) | ((uint32_t)v.a << 24);
        out.x = v.x - s_cam_pos.x;
        out.y = v.y - s_cam_pos.y;
        out.z = v.z - s_cam_pos.z;
    }
    const BfVertex* pub_spr = publish_clip_verts(dst, count);
    ensure_cam_origin_model();
    ensure_tex_uv_f32();
    const unsigned quads = count / 4u;
    sceGuDrawArray(GU_TRIANGLES, GU_INDEX_16BIT | GU_TEXTURE_32BITF | GU_COLOR_8888 |
                   GU_VERTEX_32BITF | GU_TRANSFORM_3D, (int)(quads * 6u), indices, pub_spr);
    note_tex_draw();
    s_clip_used += count;
    ++s_cur_stats.im3d_draws;
    ++s_cur_stats.draws;
    s_cur_stats.submitted_tris += quads * 2u;
    ++s_cur_stats.indexed_sprite_batches;
    s_cur_stats.indexed_sprite_quads += quads;
    return 1;
}

extern "C" int psp_gu_draw_indexed_im3d(const RwIm3DVertex* vertices, unsigned vcount,
                                        const uint16_t* indices, unsigned icount)
{
    if (!gu_is_main_cam_active() || s_rtt_raster ||
        !s_clip_planes_valid || !vertices || !indices ||
        vcount == 0 || vcount > 480 || icount < 3 || (icount % 3) != 0)
        return 0;
    flush_pending_rs_raster();
    if (s_bound_unbacked_raster) return 0;
    if (s_im3d_idx_used + icount > PSP_IM3D_IDX_CAP)
        return 0;

    float minx = vertices[0].x, miny = vertices[0].y, minz = vertices[0].z;
    float maxx = minx, maxy = miny, maxz = minz;
    for (unsigned i = 1; i < vcount; ++i)
    {
        const RwIm3DVertex& v = vertices[i];
        if (v.x < minx) minx = v.x;
        if (v.x > maxx) maxx = v.x;
        if (v.y < miny) miny = v.y;
        if (v.y > maxy) maxy = v.y;
        if (v.z < minz) minz = v.z;
        if (v.z > maxz) maxz = v.z;
    }
    const float cx = (minx + maxx) * 0.5f, cy = (miny + maxy) * 0.5f, cz = (minz + maxz) * 0.5f;
    const float ex = (maxx - minx) * 0.5f, ey = (maxy - miny) * 0.5f, ez = (maxz - minz) * 0.5f;
    const float rad = sqrtf(ex * ex + ey * ey + ez * ez);
    if (s_room_cull.active && !s_room_cull.sphere_visible(cx, cy, cz, rad)) return 1;
    if (s_draw_distance.active &&
        s_draw_distance.sphere_outside_radial(s_cam_pos.x, s_cam_pos.y, s_cam_pos.z, cx, cy, cz, rad))
        return 1;

    unsigned clip_mask = 0, guard_mask = 0;
    const int cls = classify_chunk_fast(s_fast_clip_planes, s_fast_guard_planes,
                                        cx, cy, cz, ex, ey, ez, clip_mask, guard_mask);
    if (cls < 0) return 1;
    if (cls != 1) return 0;

    ensure_clip_space(vcount);
    BfVertex* dst = s_clip_buf + s_clip_used;
    for (unsigned i = 0; i < vcount; ++i)
    {
        const RwIm3DVertex& v = vertices[i];
        BfVertex& out = dst[i];
        out.u = v.u;
        out.v = v.v;
        out.color = (uint32_t)v.r | ((uint32_t)v.g << 8) | ((uint32_t)v.b << 16) | ((uint32_t)v.a << 24);
        out.x = v.x - s_cam_pos.x;
        out.y = v.y - s_cam_pos.y;
        out.z = v.z - s_cam_pos.z;
    }
    uint16_t* dst_idx = s_im3d_idx_buf + s_im3d_idx_used;
    memcpy(dst_idx, indices, (size_t)icount * sizeof(uint16_t));
    s_im3d_idx_used += icount;

    const BfVertex* pub_v = publish_clip_verts(dst, vcount);
    const psp_cache::GeReadView<uint16_t> pub_i = psp_cache::publish(dst_idx, icount);
    ensure_cam_origin_model();
    ensure_tex_uv_f32();
    sceGuDrawArray(GU_TRIANGLES, GU_INDEX_16BIT | GU_TEXTURE_32BITF | GU_COLOR_8888 |
                   GU_VERTEX_32BITF | GU_TRANSFORM_3D, (int)icount, pub_i.data(), pub_v);
    note_tex_draw();
    s_clip_used += vcount;
    ++s_cur_stats.im3d_draws;
    ++s_cur_stats.draws;
    s_cur_stats.submitted_tris += icount / 3u;
    return 1;
}

// ============================================================================
void* RwIm3DTransform(RwIm3DVertex* pVerts, RwUInt32 numVerts, RwMatrix* ltm, RwUInt32 flags)
{
    s_im3d_verts = pVerts;
    s_im3d_count = numVerts;
    s_im3d_flags = flags;
    if (ltm)
    {
        s_im3d_ltm = *ltm;
        s_im3d_has_ltm = true;
    }
    else
    {
        s_im3d_has_ltm = false;
    }
    return pVerts;
}

int psp_gu_sphere_visible(float x, float y, float z, float r)
{
    if (!s_clip_planes_valid) return 1;
    if (s_room_cull.active && !s_room_cull.sphere_visible(x, y, z, r)) return 0;
    if (s_draw_distance.active &&
        s_draw_distance.sphere_outside_radial_limit(
            s_cam_pos.x, s_cam_pos.z, x, z, r,
            PspDrawDistance::particle_cull_radius(s_draw_distance.far_z)))
        return 0;
    if ((s_fast_clip_planes[0].x * x + s_fast_clip_planes[0].y * y + s_fast_clip_planes[0].z * z + s_fast_clip_planes[0].d + r) < 0.0f) return 0;
    if ((s_fast_clip_planes[2].x * x + s_fast_clip_planes[2].y * y + s_fast_clip_planes[2].z * z + s_fast_clip_planes[2].d + r) < 0.0f) return 0;
    if ((s_fast_clip_planes[3].x * x + s_fast_clip_planes[3].y * y + s_fast_clip_planes[3].z * z + s_fast_clip_planes[3].d + r) < 0.0f) return 0;
    if ((s_fast_clip_planes[4].x * x + s_fast_clip_planes[4].y * y + s_fast_clip_planes[4].z * z + s_fast_clip_planes[4].d + r) < 0.0f) return 0;
    if ((s_fast_clip_planes[5].x * x + s_fast_clip_planes[5].y * y + s_fast_clip_planes[5].z * z + s_fast_clip_planes[5].d + r) < 0.0f) return 0;
    if ((s_fast_clip_planes[1].x * x + s_fast_clip_planes[1].y * y + s_fast_clip_planes[1].z * z + s_fast_clip_planes[1].d + r) < 0.0f) return 0;
    if (s_occluder_cull.active_count > 0 && r > 0.0f && r <= 3.0f &&
        !s_occluder_cull.sphere_visible(x, y, z, r))
        return 0;
    return 1;
}

RwBool RwIm3DRenderPrimitive(RwPrimitiveType primType)
{
    if (!gu_is_main_cam_active() || !s_im3d_verts || s_im3d_count < 2) return TRUE;
    flush_pending_rs_raster();
    if (s_bound_unbacked_raster) return TRUE;
    ensure_gu_list_space(16384u);

    const RwUInt32 kMax = 1536;
    static BfVertex s_im3d_tmp[kMax];
    RwUInt32 cnt = s_im3d_count > kMax ? kMax : s_im3d_count;

    float minx = 1e38f, miny = 1e38f, minz = 1e38f;
    float maxx = -1e38f, maxy = -1e38f, maxz = -1e38f;
    if (s_im3d_has_ltm)
    {
        const float rx = s_im3d_ltm.right.x, ry = s_im3d_ltm.right.y, rz = s_im3d_ltm.right.z;
        const float ux = s_im3d_ltm.up.x,    uy = s_im3d_ltm.up.y,    uz = s_im3d_ltm.up.z;
        const float ax = s_im3d_ltm.at.x,    ay = s_im3d_ltm.at.y,    az = s_im3d_ltm.at.z;
        const float px = s_im3d_ltm.pos.x,   py = s_im3d_ltm.pos.y,   pz = s_im3d_ltm.pos.z;
        for (RwUInt32 i = 0; i < cnt; ++i)
        {
            const RwIm3DVertex& sv = s_im3d_verts[i];
            BfVertex& dv = s_im3d_tmp[i];
            dv.u = sv.u;
            dv.v = sv.v;
            dv.color = (uint32_t)sv.r | ((uint32_t)sv.g << 8) | ((uint32_t)sv.b << 16) | ((uint32_t)sv.a << 24);
            const float x = sv.x * rx + sv.y * ux + sv.z * ax + px;
            const float y = sv.x * ry + sv.y * uy + sv.z * ay + py;
            const float z = sv.x * rz + sv.y * uz + sv.z * az + pz;
            dv.x = x; dv.y = y; dv.z = z;
            if (x < minx) minx = x;
            if (x > maxx) maxx = x;
            if (y < miny) miny = y;
            if (y > maxy) maxy = y;
            if (z < minz) minz = z;
            if (z > maxz) maxz = z;
        }
    }
    else
    {
        for (RwUInt32 i = 0; i < cnt; ++i)
        {
            const RwIm3DVertex& sv = s_im3d_verts[i];
            BfVertex& dv = s_im3d_tmp[i];
            dv.u = sv.u;
            dv.v = sv.v;
            dv.color = (uint32_t)sv.r | ((uint32_t)sv.g << 8) | ((uint32_t)sv.b << 16) | ((uint32_t)sv.a << 24);
            const float x = sv.x, y = sv.y, z = sv.z;
            dv.x = x; dv.y = y; dv.z = z;
            if (x < minx) minx = x;
            if (x > maxx) maxx = x;
            if (y < miny) miny = y;
            if (y > maxy) maxy = y;
            if (z < minz) minz = z;
            if (z > maxz) maxz = z;
        }
    }

    const bool bounds_ok = (minx <= maxx) && (miny <= maxy) && (minz <= maxz);
    if (bounds_ok && (s_room_cull.active || s_draw_distance.active))
    {
        const float cx = (minx + maxx) * 0.5f, cy = (miny + maxy) * 0.5f, cz = (minz + maxz) * 0.5f;
        const float ex = (maxx - minx) * 0.5f, ey = (maxy - miny) * 0.5f, ez = (maxz - minz) * 0.5f;
        const float rad = sqrtf(ex * ex + ey * ey + ez * ez);
        if (s_room_cull.active && !s_room_cull.sphere_visible(cx, cy, cz, rad)) return TRUE;
        if (s_draw_distance.active &&
            s_draw_distance.sphere_outside_radial(s_cam_pos.x, s_cam_pos.y, s_cam_pos.z, cx, cy, cz, rad))
            return TRUE;
    }
    if (primType == rwPRIMTYPETRILIST && cnt >= 3)
    {
        size_t tcnt = cnt - (cnt % 3);
        bool need_clip = s_clip_planes_valid;
        unsigned gmask = 0x3Fu;
        if (need_clip && bounds_ok)
        {
            unsigned cmask = 0u;
            int ccls = classify_chunk_fast(
                s_fast_clip_planes, s_fast_guard_planes,
                (minx + maxx) * 0.5f, (miny + maxy) * 0.5f, (minz + maxz) * 0.5f,
                (maxx - minx) * 0.5f, (maxy - miny) * 0.5f, (maxz - minz) * 0.5f,
                cmask, gmask);
            if (ccls < 0) return TRUE;
            if (ccls == 1) need_clip = false;
        }
        draw_world_triangles_clipped_masked(s_im3d_tmp, tcnt, need_clip, gmask);
        s_cur_stats.im3d_draws++;
    }
    else if (primType == rwPRIMTYPETRISTRIP && cnt >= 3)
    {
        bool need_clip = s_clip_planes_valid;
        unsigned gmask = 0x3Fu;
        if (need_clip && bounds_ok)
        {
            unsigned cmask = 0u;
            int ccls = classify_chunk_fast(
                s_fast_clip_planes, s_fast_guard_planes,
                (minx + maxx) * 0.5f, (miny + maxy) * 0.5f, (minz + maxz) * 0.5f,
                (maxx - minx) * 0.5f, (maxy - miny) * 0.5f, (maxz - minz) * 0.5f,
                cmask, gmask);
            if (ccls < 0) return TRUE;
            if (ccls == 1) need_clip = false;
        }
        if (!need_clip && cnt <= CLIP_SCRATCH_VERTS)
        {
            // Fast path: submit GU_TRIANGLE_STRIP directly (3x fewer vertices, zero strip expansion).
            ensure_clip_space(cnt);
            BfVertex* dst = s_clip_buf + s_clip_used;
            psp_copy_verts_cam_rel(dst, s_im3d_tmp, (size_t)cnt, s_cam_pos);
            const BfVertex* pub_strip = publish_clip_verts(dst, cnt);
            ensure_cam_origin_model();
            ensure_tex_uv_f32();
            sceGuDrawArray(GU_TRIANGLE_STRIP,
                           GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_3D,
                           (int)cnt, NULL, pub_strip);
            note_tex_draw();
            s_clip_used += cnt;
            s_cur_stats.im3d_draws++;
            s_cur_stats.draws++;
            s_cur_stats.submitted_tris += (cnt >= 2) ? (cnt - 2u) : 0u;
            return TRUE;
        }
        size_t out = 0;
        for (RwUInt32 i = 0; i + 2 < cnt; ++i)
        {
            if (i & 1u)
            {
                s_world_tri_tmp[out++] = s_im3d_tmp[i];
                s_world_tri_tmp[out++] = s_im3d_tmp[i + 2];
                s_world_tri_tmp[out++] = s_im3d_tmp[i + 1];
            }
            else
            {
                s_world_tri_tmp[out++] = s_im3d_tmp[i];
                s_world_tri_tmp[out++] = s_im3d_tmp[i + 1];
                s_world_tri_tmp[out++] = s_im3d_tmp[i + 2];
            }
            if (out == 1536)
            {
                draw_world_triangles_clipped_masked(s_world_tri_tmp, out, need_clip, gmask);
                s_cur_stats.im3d_draws++;
                out = 0;
            }
        }
        if (out >= 3)
        {
            draw_world_triangles_clipped_masked(s_world_tri_tmp, out, need_clip, gmask);
            s_cur_stats.im3d_draws++;
        }
    }
    else if (primType == rwPRIMTYPETRIFAN && cnt >= 3)
    {
        bool need_clip = s_clip_planes_valid;
        unsigned gmask = 0x3Fu;
        if (need_clip && bounds_ok)
        {
            unsigned cmask = 0u;
            int ccls = classify_chunk_fast(
                s_fast_clip_planes, s_fast_guard_planes,
                (minx + maxx) * 0.5f, (miny + maxy) * 0.5f, (minz + maxz) * 0.5f,
                (maxx - minx) * 0.5f, (maxy - miny) * 0.5f, (maxz - minz) * 0.5f,
                cmask, gmask);
            if (ccls < 0) return TRUE;
            if (ccls == 1) need_clip = false;
        }
        size_t out = 0;
        for (RwUInt32 i = 1; i + 1 < cnt; ++i)
        {
            s_world_tri_tmp[out++] = s_im3d_tmp[0];
            s_world_tri_tmp[out++] = s_im3d_tmp[i];
            s_world_tri_tmp[out++] = s_im3d_tmp[i + 1];
            if (out == 1536)
            {
                draw_world_triangles_clipped_masked(s_world_tri_tmp, out, need_clip, gmask);
                s_cur_stats.im3d_draws++;
                out = 0;
            }
        }
        if (out >= 3)
        {
            draw_world_triangles_clipped_masked(s_world_tri_tmp, out, need_clip, gmask);
            s_cur_stats.im3d_draws++;
        }
    }
    else if ((primType == rwPRIMTYPELINELIST || primType == rwPRIMTYPEPOLYLINE) && cnt >= 2)
    {
        const bool is_strip = (primType == rwPRIMTYPEPOLYLINE);
        const RwUInt32 seg_count = is_strip ? (cnt - 1u) : (cnt / 2u);
        size_t out_lines = 0;
        const size_t max_out = 1536u;
        const PspFastPlane& np = s_fast_clip_planes[0];
        for (RwUInt32 s = 0; s < seg_count && out_lines + 2u <= max_out; ++s)
        {
            BfVertex a = s_im3d_tmp[is_strip ? s : (s * 2u)];
            BfVertex b = s_im3d_tmp[is_strip ? (s + 1u) : (s * 2u + 1u)];
            if (s_clip_planes_valid)
            {
                const float da = np.x * a.x + np.y * a.y + np.z * a.z + np.d;
                const float db = np.x * b.x + np.y * b.y + np.z * b.z + np.d;
                if (da < 0.0f && db < 0.0f) continue;
                if (da < 0.0f || db < 0.0f)
                {
                    const float t = da / (da - db);
                    BfVertex mid;
                    mid.u = a.u + (b.u - a.u) * t;
                    mid.v = a.v + (b.v - a.v) * t;
                    mid.x = a.x + (b.x - a.x) * t;
                    mid.y = a.y + (b.y - a.y) * t;
                    mid.z = a.z + (b.z - a.z) * t;
                    uint32_t mc = 0u;
                    for (int ch = 0; ch < 32; ch += 8)
                    {
                        const float ca = (float)((a.color >> ch) & 0xFFu);
                        const float cb = (float)((b.color >> ch) & 0xFFu);
                        const uint32_t cv = (uint32_t)(ca + (cb - ca) * t);
                        mc |= (cv & 0xFFu) << ch;
                    }
                    mid.color = mc;
                    if (da < 0.0f) a = mid;
                    else b = mid;
                }
            }
            s_world_tri_tmp[out_lines++] = a;
            s_world_tri_tmp[out_lines++] = b;
        }
        if (out_lines >= 2u)
        {
            ensure_clip_space(out_lines);
            BfVertex* dst = s_clip_buf + s_clip_used;
            psp_copy_verts_cam_rel(dst, s_world_tri_tmp, out_lines, s_cam_pos);
            const BfVertex* pub_lines = publish_clip_verts(dst, out_lines);
            ensure_cam_origin_model();
            ensure_tex_uv_f32();
            sceGuDrawArray(GU_LINES,
                           GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_3D,
                           (int)out_lines, NULL, pub_lines);
            note_tex_draw();
            s_clip_used += out_lines;
            s_cur_stats.im3d_draws++;
        }
    }
    else
    {
        ensure_clip_space(cnt);
        if (cnt <= CLIP_SCRATCH_VERTS)
        {
            BfVertex* dst = s_clip_buf + s_clip_used;
            psp_copy_verts_cam_rel(dst, s_im3d_tmp, (size_t)cnt, s_cam_pos);
            const BfVertex* pub_im3d = publish_clip_verts(dst, cnt);
            ensure_cam_origin_model();
            ensure_tex_uv_f32();
            sceGuDrawArray(rw_prim_to_gu(primType),
                           GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_3D,
                           (int)cnt, NULL, pub_im3d);
            note_tex_draw();
            s_clip_used += cnt;
            s_cur_stats.im3d_draws++;
        }
    }
    return TRUE;
}

RwBool RwIm3DEnd(void)
{
    s_im3d_verts = NULL;
    s_im3d_count = 0;
    s_im3d_has_ltm = false;
    return TRUE;
}

static void flush_goo_ice_batch(size_t& used, bool use_world_model,
                                float& minx, float& miny, float& minz,
                                float& maxx, float& maxy, float& maxz)
{
    if (used < 3u)
    {
        used = 0u;
        return;
    }
    ensure_gu_list_space(16384u);
    bool need_clip = s_clip_planes_valid;
    unsigned gmask = 0x3Fu;
    if (need_clip && minx <= maxx && miny <= maxy && minz <= maxz)
    {
        unsigned cmask = 0u;
        const int ccls = classify_chunk_fast(
            s_fast_clip_planes, s_fast_guard_planes,
            (minx + maxx) * 0.5f, (miny + maxy) * 0.5f, (minz + maxz) * 0.5f,
            (maxx - minx) * 0.5f, (maxy - miny) * 0.5f, (maxz - minz) * 0.5f,
            cmask, gmask);
        if (ccls < 0)
        {
            used = 0u;
            minx = miny = minz = 1e38f;
            maxx = maxy = maxz = -1e38f;
            return;
        }
        if (ccls == 1) need_clip = false;
    }
    draw_world_triangles_clipped_planes(s_guard_planes, s_world_tri_tmp, used,
                                        need_clip, gmask & 0x3Du, use_world_model);
    s_cur_stats.im3d_draws++;
    used = 0u;
    minx = miny = minz = 1e38f;
    maxx = maxy = maxz = -1e38f;
}

void psp_gu_render_goo_ice_overlay(RpAtomic* atomic,
                                   RwTexture* ice_tex,
                                   const RwRGBA* prelit,
                                   const RwTexCoords* orig_uvs,
                                   const uint8_t* alpha_bytes,
                                   const RwV3d* ref_pos)
{
    if (!gu_is_main_cam_active() || !atomic || !atomic->geometry || !orig_uvs || !alpha_bytes)
        return;
    RpGeometry* geom = atomic->geometry;
    if (!geom->morphTarget || !geom->morphTarget->verts || !geom->triangles ||
        geom->numTriangles <= 0 || geom->numVertices <= 0)
        return;

    void* prev_raster = NULL;
    psp_gu_render_state_get(rwRENDERSTATETEXTURERASTER, &prev_raster);
    void* prev_valpha = s_render_states[rwRENDERSTATEVERTEXALPHAENABLE];
    void* prev_zwrite = s_render_states[rwRENDERSTATEZWRITEENABLE];
    void* prev_srcblend = s_render_states[rwRENDERSTATESRCBLEND];
    void* prev_dstblend = s_render_states[rwRENDERSTATEDESTBLEND];
    const unsigned int prev_depth_offset = s_depth_offset;

    clear_pending_rs_raster();
    bind_psp_raster_fast(ice_tex ? ice_tex->raster : NULL,
                         ice_tex ? ice_tex->filterAddressing : 0u);
    if (s_bound_unbacked_raster)
    {
        psp_gu_render_state_set(rwRENDERSTATETEXTURERASTER, prev_raster);
        return;
    }

    psp_gu_render_state_set(rwRENDERSTATEZWRITEENABLE, (void*)FALSE);
    psp_gu_render_state_set(rwRENDERSTATEVERTEXALPHAENABLE, (void*)TRUE);
    psp_gu_render_state_set(rwRENDERSTATESRCBLEND, (void*)rwBLENDSRCALPHA);
    psp_gu_render_state_set(rwRENDERSTATEDESTBLEND, (void*)rwBLENDINVSRCALPHA);

    const unsigned int depth_offset =
        psp_goo_ice_depth_offset(s_render_states[rwRENDERSTATEZTESTENABLE] != NULL);
    if (depth_offset != s_depth_offset)
    {
        s_depth_offset = depth_offset;
        sceGuDepthOffset(depth_offset);
    }

    RwFrame* frame = (RwFrame*)atomic->object.object.parent;
    const RwMatrix* ltm = frame ? RwFrameGetLTM(frame) : NULL;
    const bool identity = (!ltm || is_identity_rwmat(ltm));
    const bool use_ref_fallback = (!ltm && ref_pos != NULL &&
                                   (ref_pos->x != 0.0f || ref_pos->y != 0.0f || ref_pos->z != 0.0f));
    const bool use_world_model = identity && !use_ref_fallback;

    const RwV3d* verts = geom->morphTarget->verts;
    const RpTriangle* tris = geom->triangles;
    const uint32_t nverts = (uint32_t)geom->numVertices;
    const uint32_t ntris = (uint32_t)geom->numTriangles;

    size_t used = 0u;
    float minx = 1e38f, miny = 1e38f, minz = 1e38f;
    float maxx = -1e38f, maxy = -1e38f, maxz = -1e38f;

    for (uint32_t ti = 0u; ti < ntris; ++ti)
    {
        const uint16_t i0 = tris[ti].vertIndex[0];
        const uint16_t i1 = tris[ti].vertIndex[1];
        const uint16_t i2 = tris[ti].vertIndex[2];
        if (i0 >= nverts || i1 >= nverts || i2 >= nverts) continue;
        const uint8_t a0 = alpha_bytes[i0];
        const uint8_t a1 = alpha_bytes[i1];
        const uint8_t a2 = alpha_bytes[i2];
        if ((a0 | a1 | a2) == 0u) continue;

        if (used + 3u > 1536u)
        {
            flush_goo_ice_batch(used, use_world_model, minx, miny, minz, maxx, maxy, maxz);
        }

        const uint16_t idxs[3] = { i0, i1, i2 };
        const uint8_t alphas[3] = { a0, a1, a2 };
        for (int k = 0; k < 3; ++k)
        {
            const uint16_t vi = idxs[k];
            const RwV3d& sv = verts[vi];
            float x, y, z;
            if (!identity && ltm)
            {
                x = sv.x * ltm->right.x + sv.y * ltm->up.x + sv.z * ltm->at.x + ltm->pos.x;
                y = sv.x * ltm->right.y + sv.y * ltm->up.y + sv.z * ltm->at.y + ltm->pos.y;
                z = sv.x * ltm->right.z + sv.y * ltm->up.z + sv.z * ltm->at.z + ltm->pos.z;
            }
            else if (use_ref_fallback)
            {
                x = sv.x + ref_pos->x;
                y = sv.y + ref_pos->y;
                z = sv.z + ref_pos->z;
            }
            else
            {
                x = sv.x;
                y = sv.y;
                z = sv.z;
            }

            BfVertex& dv = s_world_tri_tmp[used++];
            dv.u = orig_uvs[vi].u;
            dv.v = orig_uvs[vi].v;
            if (prelit)
            {
                const RwRGBA& c = prelit[vi];
                dv.color = (uint32_t)c.red | ((uint32_t)c.green << 8) |
                           ((uint32_t)c.blue << 16) | ((uint32_t)alphas[k] << 24);
            }
            else
            {
                dv.color = 0x00FFFFFFu | ((uint32_t)alphas[k] << 24);
            }
            dv.x = x;
            dv.y = y;
            dv.z = z;
            if (x < minx) minx = x;
            if (x > maxx) maxx = x;
            if (y < miny) miny = y;
            if (y > maxy) maxy = y;
            if (z < minz) minz = z;
            if (z > maxz) maxz = z;
        }
    }

    if (used >= 3u)
    {
        flush_goo_ice_batch(used, use_world_model, minx, miny, minz, maxx, maxy, maxz);
    }

    if (s_depth_offset != prev_depth_offset)
    {
        s_depth_offset = prev_depth_offset;
        sceGuDepthOffset(prev_depth_offset);
    }
    psp_gu_render_state_set(rwRENDERSTATESRCBLEND, prev_srcblend);
    psp_gu_render_state_set(rwRENDERSTATEDESTBLEND, prev_dstblend);
    psp_gu_render_state_set(rwRENDERSTATEVERTEXALPHAENABLE, prev_valpha);
    psp_gu_render_state_set(rwRENDERSTATEZWRITEENABLE, prev_zwrite);
    psp_gu_render_state_set(rwRENDERSTATETEXTURERASTER, prev_raster);
}

// ============================================================================
// RpPTank particle billboard renderer (PSP GU)
// ============================================================================
static void flush_ptank_batch(BfVertex* batch, int& batch_verts,
                              float& bmin_x, float& bmax_x,
                              float& bmin_y, float& bmax_y,
                              float& bmin_z, float& bmax_z)
{
    if (batch_verts < 3) { batch_verts = 0; return; }
    bool need_clip = s_clip_planes_valid;
    unsigned gmask = 0x3Fu;
    if (need_clip && bmin_x <= bmax_x && bmin_y <= bmax_y && bmin_z <= bmax_z)
    {
        unsigned cmask = 0u;
        int ccls = classify_chunk_fast(
            s_fast_clip_planes, s_fast_guard_planes,
            (bmin_x + bmax_x) * 0.5f, (bmin_y + bmax_y) * 0.5f, (bmin_z + bmax_z) * 0.5f,
            (bmax_x - bmin_x) * 0.5f, (bmax_y - bmin_y) * 0.5f, (bmax_z - bmin_z) * 0.5f,
            cmask, gmask);
        if (ccls < 0)
        {
            batch_verts = 0;
            bmin_x = bmin_y = bmin_z = 1e38f;
            bmax_x = bmax_y = bmax_z = -1e38f;
            return;
        }
        if (ccls == 1) need_clip = false;
    }
    draw_world_triangles_clipped_masked(batch, (size_t)batch_verts, need_clip, gmask);
    batch_verts = 0;
    bmin_x = bmin_y = bmin_z = 1e38f;
    bmax_x = bmax_y = bmax_z = -1e38f;
}

static void flush_ptank_fast_batch(BfVertex*& fast_base, int& fast_verts)
{
    if (fast_verts < 3 || !fast_base)
    {
        fast_verts = 0;
        return;
    }
    writeback_clip_range(fast_base, (size_t)fast_verts * sizeof(BfVertex));
    ensure_cam_origin_model();
    ensure_tex_uv_f32();
    sceGuDrawArray(GU_TRIANGLES,
                   GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_3D,
                   fast_verts, NULL, fast_base);
    note_tex_draw();
    s_clip_used += (size_t)fast_verts;
    s_cur_stats.draws++;
    s_cur_stats.submitted_tris += (uint32_t)(fast_verts / 3);
    fast_base = NULL;
    fast_verts = 0;
}

static __attribute__((noinline, optimize("Os")))
void ptank_emit_quad_slow(const RwV3d corner[4], const uint32_t col4[4],
                          const float u4[4], const float v4[4],
                          BfVertex* s_ptank_batch, int& batch_verts,
                          BfVertex*& fast_base, int& fast_verts,
                          float& bmin_x, float& bmax_x,
                          float& bmin_y, float& bmax_y,
                          float& bmin_z, float& bmax_z, int max_verts)
{
    static const int kIdx[6] = { 0, 2, 1, 1, 2, 3 };
    for (int k = 0; k < 4; ++k)
    {
        if (corner[k].x < bmin_x) bmin_x = corner[k].x;
        if (corner[k].x > bmax_x) bmax_x = corner[k].x;
        if (corner[k].y < bmin_y) bmin_y = corner[k].y;
        if (corner[k].y > bmax_y) bmax_y = corner[k].y;
        if (corner[k].z < bmin_z) bmin_z = corner[k].z;
        if (corner[k].z > bmax_z) bmax_z = corner[k].z;
    }
    for (int k = 0; k < 6; ++k)
    {
        int ci = kIdx[k];
        BfVertex& dv = s_ptank_batch[batch_verts++];
        dv.u = u4[ci];
        dv.v = v4[ci];
        dv.color = col4[ci];
        dv.x = corner[ci].x;
        dv.y = corner[ci].y;
        dv.z = corner[ci].z;
    }
    if (batch_verts >= max_verts)
    {
        flush_ptank_fast_batch(fast_base, fast_verts);
        flush_ptank_batch(s_ptank_batch, batch_verts, bmin_x, bmax_x, bmin_y, bmax_y, bmin_z, bmax_z);
    }
}

static inline void psp_ptank_fast_sincos(float ang, float& sa, float& ca)
{
    static const float kInvTwoPi = 0.15915494309f;
    static const float kTwoPi = 6.28318530718f;
    static const float kPi = 3.14159265359f;
    static const float kHalfPi = 1.57079632679f;
    const float k = floorf(ang * kInvTwoPi + 0.5f);
    const float x = ang - k * kTwoPi;
    const float y = 1.2732395447f * x - 0.40528473456f * x * fabsf(x);
    sa = 0.225f * (y * fabsf(y) - y) + y;
    float xc = x + kHalfPi;
    if (xc > kPi) xc -= kTwoPi;
    const float yc = 1.2732395447f * xc - 0.40528473456f * xc * fabsf(xc);
    ca = 0.225f * (yc * fabsf(yc) - yc) + yc;
}

RpAtomic* psp_gu_ptank_render_callback(RpAtomic* atomic)
{
    if (!gu_is_main_cam_active() || !atomic) return atomic;
    if (!(atomic->object.object.flags & rpATOMICRENDER)) return atomic;

    RpPTankAtomicExtPrv* prv = RPATOMICPTANKPLUGINDATA(atomic);
    if (!prv || prv->actPCount <= 0) return atomic;

    RwInt32 count = prv->actPCount;
    if (count > prv->maxPCount) count = prv->maxPCount;
    if (count <= 0) return atomic;

    const RpPTankData& pd = prv->publicData;
    const RwUInt32 dflags = (RwUInt32)pd.format.dataFlags;

    // Bind material texture if present (save/restore previous raster cleanly)
    void* prev_raster = NULL;
    psp_gu_render_state_get(rwRENDERSTATETEXTURERASTER, &prev_raster);
    RwTexture* tex = NULL;
    if (atomic->geometry && atomic->geometry->matList.materials &&
        atomic->geometry->matList.numMaterials > 0 && atomic->geometry->matList.materials[0])
    {
        tex = atomic->geometry->matList.materials[0]->texture;
    }
    clear_pending_rs_raster();
    bind_psp_raster_fast(tex ? tex->raster : NULL, tex ? tex->filterAddressing : 0);
    if (s_bound_unbacked_raster)
    {
        psp_gu_render_state_set(rwRENDERSTATETEXTURERASTER, prev_raster);
        return atomic;
    }

    // Save current render states affected by PTank (skip redundant state transitions).
    void* prev_cull = s_render_states[rwRENDERSTATECULLMODE];
    void* prev_zwrite = s_render_states[rwRENDERSTATEZWRITEENABLE];
    void* prev_alpha = s_render_states[rwRENDERSTATEVERTEXALPHAENABLE];
    void* prev_src = s_render_states[rwRENDERSTATESRCBLEND];
    void* prev_dst = s_render_states[rwRENDERSTATEDESTBLEND];

    void* const want_alpha = (void*)(uintptr_t)(pd.vertexAlphaBlend ? 1 : 0);
    if (prev_cull != (void*)rwCULLMODECULLNONE)
        psp_gu_render_state_set(rwRENDERSTATECULLMODE, (void*)rwCULLMODECULLNONE);
    if (prev_zwrite != (void*)FALSE)
        psp_gu_render_state_set(rwRENDERSTATEZWRITEENABLE, (void*)FALSE);
    if (prev_alpha != want_alpha)
        psp_gu_render_state_set(rwRENDERSTATEVERTEXALPHAENABLE, want_alpha);
    if (pd.srcBlend != 0 && prev_src != (void*)(uintptr_t)pd.srcBlend)
        psp_gu_render_state_set(rwRENDERSTATESRCBLEND, (void*)(uintptr_t)pd.srcBlend);
    if (pd.dstBlend != 0 && prev_dst != (void*)(uintptr_t)pd.dstBlend)
        psp_gu_render_state_set(rwRENDERSTATEDESTBLEND, (void*)(uintptr_t)pd.dstBlend);

    // Camera billboard basis in world space
    RwV3d cam_right = { 1.0f, 0.0f, 0.0f };
    RwV3d cam_up = { 0.0f, 1.0f, 0.0f };
    if (s_active_cam && s_active_cam->object.object.parent)
    {
        const RwMatrix* cam_ltm = &((RwFrame*)s_active_cam->object.object.parent)->ltm;
        cam_right = cam_ltm->right;
        cam_up = cam_ltm->up;
    }

    const RwFrame* aframe = (const RwFrame*)atomic->object.object.parent;
    const RwMatrix* altm = (aframe && !is_identity_rwmat(&aframe->ltm)) ? &aframe->ltm : NULL;

    const RpPTankLockStruct& c_pos    = pd.clusters[0];
    const RpPTankLockStruct& c_col    = pd.clusters[1];
    const RpPTankLockStruct& c_size   = pd.clusters[2];
    const RpPTankLockStruct& c_mat    = pd.clusters[3];
    const RpPTankLockStruct& c_rot    = pd.clusters[5];
    const RpPTankLockStruct& c_vcol   = pd.clusters[6];
    const RpPTankLockStruct& c_uv2    = pd.clusters[7];
    const RpPTankLockStruct& c_uv4    = pd.clusters[8];

    const bool has_pos   = (dflags & rpPTANKDFLAGPOSITION) && c_pos.data;
    const bool has_col   = (dflags & rpPTANKDFLAGCOLOR) && c_col.data;
    const bool has_size  = (dflags & rpPTANKDFLAGSIZE) && c_size.data;
    const bool has_mat   = (dflags & rpPTANKDFLAGMATRIX) && c_mat.data;
    const bool has_rot   = (dflags & rpPTANKDFLAG2DROTATE) && c_rot.data;
    const bool has_vcol  = (dflags & rpPTANKDFLAGVTXCOLOR) && c_vcol.data;
    const bool has_uv2   = (dflags & rpPTANKDFLAGVTX2TEXCOORDS) && c_uv2.data;
    const bool has_uv4   = (dflags & rpPTANKDFLAGVTX4TEXCOORDS) && c_uv4.data;
    const bool use_center = (dflags & rpPTANKDFLAGUSECENTER) != 0u;
    const bool alpha_blend = (pd.vertexAlphaBlend != 0);

    static const int kSlowBatchQuads = 128; // 256 tris = 768 BfVertex (reuses s_world_tri_tmp[0..767])
    static const int kFastBatchQuads = 256; // 512 tris = 1536 BfVertex directly in s_clip_buf
    BfVertex* const s_ptank_batch = s_world_tri_tmp;
    int batch_verts = 0;
    BfVertex* fast_base = NULL;
    int fast_verts = 0;
    float bmin_x = 1e38f, bmin_y = 1e38f, bmin_z = 1e38f;
    float bmax_x = -1e38f, bmax_y = -1e38f, bmax_z = -1e38f;

    const float cx_cam = s_cam_pos.x, cy_cam = s_cam_pos.y, cz_cam = s_cam_pos.z;
    const bool check_clip = s_clip_planes_valid;
    const bool check_room = check_clip && s_room_cull.active;
    const bool check_dd = check_clip && s_draw_distance.active;
    const float dd_part_lim = check_dd ? PspDrawDistance::particle_cull_radius(s_draw_distance.far_z) : 0.0f;
    const bool check_occ = check_clip && (s_occluder_cull.active_count > 0);
    const PspFastPlane* const fclip = s_fast_clip_planes;
    const PspFastPlane* const fguard = s_fast_guard_planes;

    // Specialized zero-branch fast path for standard unrotated billboard sprite pools
    // (ptank_pool__pos_color_size_uv2 used by xParSys in B302/B303 and across all worlds).
    if (__builtin_expect(has_pos && !has_mat && !has_rot && !has_vcol && has_uv2 &&
                         !altm && !use_center && fabsf(pd.cRotate) <= 1e-4f, 1))
    {
        const uint8_t* p_ptr = c_pos.data;
        const size_t p_stride = (size_t)c_pos.stride;
        const uint8_t* sz_ptr = has_size ? c_size.data : NULL;
        const size_t sz_stride = (size_t)c_size.stride;
        const uint8_t* col_ptr = has_col ? c_col.data : NULL;
        const size_t col_stride = (size_t)c_col.stride;
        const uint8_t* uv_ptr = c_uv2.data;
        const size_t uv_stride = (size_t)c_uv2.stride;
        const float const_hx = pd.cSize.x * 0.5f;
        const float const_hy = pd.cSize.y * 0.5f;
        const RwRGBA const_c = pd.cColor;
        const uint32_t const_packed = psp_ptank_pack_rgba(const_c.red, const_c.green, const_c.blue, const_c.alpha);
        const float crx = cam_right.x, cry = cam_right.y, crz = cam_right.z;
        const float cux = cam_up.x,    cuy = cam_up.y,    cuz = cam_up.z;

        if (!(alpha_blend && !has_col && const_c.alpha == 0) &&
            !(!has_size && (const_hx <= 0.0f || const_hy <= 0.0f)))
        {
            for (RwInt32 i = 0; i < count; ++i, p_ptr += p_stride, sz_ptr += sz_stride,
                                           col_ptr += col_stride, uv_ptr += uv_stride)
            {
                uint32_t packed = const_packed;
                if (col_ptr)
                {
                    const RwRGBA c = *(const RwRGBA*)col_ptr;
                    if (alpha_blend && c.alpha == 0) continue;
                    packed = psp_ptank_pack_rgba(c.red, c.green, c.blue, c.alpha);
                }
                float hx = const_hx, hy = const_hy;
                if (sz_ptr)
                {
                    const RwV2d sz = *(const RwV2d*)sz_ptr;
                    hx = sz.x * 0.5f;
                    hy = sz.y * 0.5f;
                    if (hx <= 0.0f || hy <= 0.0f) continue;
                }
                const RwV3d p = *(const RwV3d*)p_ptr;
                bool inside_guard = false;
                if (check_clip)
                {
                    const float pr = psp_ptank_quad_radius(hx, hy);
                    if (__builtin_expect(check_room, 0) && !s_room_cull.sphere_visible(p.x, p.y, p.z, pr)) continue;
                    if (__builtin_expect(check_dd, 0) && s_draw_distance.sphere_outside_radial_limit(cx_cam, cz_cam, p.x, p.z, pr, dd_part_lim)) continue;
                    const int cls = psp_ptank_classify_sphere_5plus1(fclip, fguard, p.x, p.y, p.z, pr);
                    if (cls < 0) continue;
                    if (__builtin_expect(check_occ && pr > 0.0f && pr <= 3.0f, 0) && !s_occluder_cull.sphere_visible(p.x, p.y, p.z, pr)) continue;
                    inside_guard = (cls == 1);
                }
                const float rx = crx * hx, ry = cry * hx, rz = crz * hx;
                const float ux = cux * hy, uy = cuy * hy, uz = cuz * hy;
                const RwTexCoords* uv = (const RwTexCoords*)uv_ptr;
                const float u0 = uv[0].u, v0 = uv[0].v;
                const float u1 = uv[1].u, v1 = uv[1].v;
                if (__builtin_expect(inside_guard, 1))
                {
                    const float px = p.x - cx_cam;
                    const float py = p.y - cy_cam;
                    const float pz = p.z - cz_cam;
                    if (!fast_base)
                    {
                        ensure_clip_space(kFastBatchQuads * 6);
                        fast_base = s_clip_buf + s_clip_used;
                        fast_verts = 0;
                    }
                    BfVertex* dv = fast_base + fast_verts;
                    dv[0].u = u0; dv[0].v = v0; dv[0].color = packed; dv[0].x = px - rx + ux; dv[0].y = py - ry + uy; dv[0].z = pz - rz + uz;
                    dv[1].u = u0; dv[1].v = v1; dv[1].color = packed; dv[1].x = px - rx - ux; dv[1].y = py - ry - uy; dv[1].z = pz - rz - uz;
                    dv[2].u = u1; dv[2].v = v0; dv[2].color = packed; dv[2].x = px + rx + ux; dv[2].y = py + ry + uy; dv[2].z = pz + rz + uz;
                    dv[3] = dv[2];
                    dv[4] = dv[1];
                    dv[5].u = u1; dv[5].v = v1; dv[5].color = packed; dv[5].x = px + rx - ux; dv[5].y = py + ry - uy; dv[5].z = pz + rz - uz;
                    fast_verts += 6;
                    if (__builtin_expect(fast_verts >= kFastBatchQuads * 6, 0))
                    {
                        flush_ptank_fast_batch(fast_base, fast_verts);
                    }
                }
                else
                {
                    const RwV3d corner[4] = {
                        { p.x - rx + ux, p.y - ry + uy, p.z - rz + uz },
                        { p.x + rx + ux, p.y + ry + uy, p.z + rz + uz },
                        { p.x - rx - ux, p.y - ry - uy, p.z - rz - uz },
                        { p.x + rx - ux, p.y + ry - uy, p.z + rz - uz },
                    };
                    const uint32_t col4[4] = { packed, packed, packed, packed };
                    const float u4[4] = { u0, u1, u0, u1 };
                    const float v4[4] = { v0, v0, v1, v1 };
                    ptank_emit_quad_slow(corner, col4, u4, v4, s_ptank_batch, batch_verts,
                                         fast_base, fast_verts, bmin_x, bmax_x, bmin_y, bmax_y,
                                         bmin_z, bmax_z, kSlowBatchQuads * 6);
                }
            }
        }
        goto ptank_done;
    }

    {
    float const_u4[4] = { 0.0f, 1.0f, 0.0f, 1.0f };
    float const_v4[4] = { 0.0f, 0.0f, 1.0f, 1.0f };
    if (!has_uv4 && !has_uv2)
    {
        if (dflags & rpPTANKDFLAGCNSVTX2TEXCOORDS)
        {
            const_u4[0] = pd.cUV[0].u; const_v4[0] = pd.cUV[0].v;
            const_u4[1] = pd.cUV[1].u; const_v4[1] = pd.cUV[0].v;
            const_u4[2] = pd.cUV[0].u; const_v4[2] = pd.cUV[1].v;
            const_u4[3] = pd.cUV[1].u; const_v4[3] = pd.cUV[1].v;
        }
        else if (dflags & rpPTANKDFLAGCNSVTX4TEXCOORDS)
        {
            for (int k = 0; k < 4; ++k) { const_u4[k] = pd.cUV[k].u; const_v4[k] = pd.cUV[k].v; }
        }
    }
    const float ccx = use_center ? pd.cCenter.x : 0.0f;
    const float ccy = use_center ? pd.cCenter.y : 0.0f;
    const float c_abs_sum = fabsf(ccx) + fabsf(ccy);
    for (RwInt32 i = 0; i < count; ++i)
    {
        // Fast-reject invisible slots (alpha == 0) BEFORE sqrtf / frustum / guardband / sincos math.
        uint32_t col4[4];
        if (!has_vcol)
        {
            const RwRGBA c = has_col ? *(const RwRGBA*)(c_col.data + (size_t)i * (size_t)c_col.stride) : pd.cColor;
            if (alpha_blend && c.alpha == 0) continue;
            const uint32_t packed = psp_ptank_pack_rgba(c.red, c.green, c.blue, c.alpha);
            col4[0] = col4[1] = col4[2] = col4[3] = packed;
        }
        else
        {
            const RwRGBA* vc = (const RwRGBA*)(c_vcol.data + (size_t)i * (size_t)c_vcol.stride);
            if (alpha_blend && (vc[0].alpha | vc[1].alpha | vc[2].alpha | vc[3].alpha) == 0) continue;
            for (int k = 0; k < 4; ++k)
            {
                col4[k] = psp_ptank_pack_rgba(vc[k].red, vc[k].green, vc[k].blue, vc[k].alpha);
            }
        }

        // Corner positions: 0=TL, 1=TR, 2=BL, 3=BR
        RwV3d corner[4];
        bool quad_inside_guard = false;
        if (has_mat)
        {
            const RwMatrix* pm = (const RwMatrix*)(c_mat.data + (size_t)i * (size_t)c_mat.stride);
            const float rx_x = pm->right.x * 0.5f, rx_y = pm->right.y * 0.5f, rx_z = pm->right.z * 0.5f;
            const float ry_x = pm->up.x * 0.5f,    ry_y = pm->up.y * 0.5f,    ry_z = pm->up.z * 0.5f;
            if (check_clip)
            {
                const float r2 = rx_x * rx_x + rx_y * rx_y + rx_z * rx_z +
                                 ry_x * ry_x + ry_y * ry_y + ry_z * ry_z;
                const float pr = r2 > 0.0f ? sqrtf(r2) : 0.25f;
                const float px0 = pm->pos.x, py0 = pm->pos.y, pz0 = pm->pos.z;
                if (check_room && !s_room_cull.sphere_visible(px0, py0, pz0, pr)) continue;
                if (check_dd && s_draw_distance.sphere_outside_radial_limit(cx_cam, cz_cam, px0, pz0, pr, dd_part_lim)) continue;
                const int cls = psp_ptank_classify_sphere_5plus1(fclip, fguard, px0, py0, pz0, pr);
                if (cls < 0) continue;
                if (__builtin_expect(check_occ && pr > 0.0f && pr <= 3.0f, 0) && !s_occluder_cull.sphere_visible(px0, py0, pz0, pr)) continue;
                quad_inside_guard = (cls == 1);
            }
            const float px = quad_inside_guard ? (pm->pos.x - cx_cam) : pm->pos.x;
            const float py = quad_inside_guard ? (pm->pos.y - cy_cam) : pm->pos.y;
            const float pz = quad_inside_guard ? (pm->pos.z - cz_cam) : pm->pos.z;
            corner[0].x = px - rx_x + ry_x; corner[0].y = py - rx_y + ry_y; corner[0].z = pz - rx_z + ry_z;
            corner[1].x = px + rx_x + ry_x; corner[1].y = py + rx_y + ry_y; corner[1].z = pz + rx_z + ry_z;
            corner[2].x = px - rx_x - ry_x; corner[2].y = py - rx_y - ry_y; corner[2].z = pz - rx_z - ry_z;
            corner[3].x = px + rx_x - ry_x; corner[3].y = py + rx_y - ry_y; corner[3].z = pz + rx_z - ry_z;
        }
        else if (has_pos)
        {
            RwV2d sz = has_size ? *(const RwV2d*)(c_size.data + (size_t)i * (size_t)c_size.stride) : pd.cSize;
            float hx = sz.x * 0.5f;
            float hy = sz.y * 0.5f;
            // ptank_pool__pos_color_size_uv2::flush() hides unused slots by zeroing size.x only.
            if (hx <= 0.0f || hy <= 0.0f) continue;

            RwV3d p = *(const RwV3d*)(c_pos.data + (size_t)i * (size_t)c_pos.stride);
            if (altm)
            {
                RwV3d wp;
                wp.x = p.x * altm->right.x + p.y * altm->up.x + p.z * altm->at.x + altm->pos.x;
                wp.y = p.x * altm->right.y + p.y * altm->up.y + p.z * altm->at.y + altm->pos.y;
                wp.z = p.x * altm->right.z + p.y * altm->up.z + p.z * altm->at.z + altm->pos.z;
                p = wp;
            }

            // Early per-particle frustum/distance/room/occluder cull before sincos and quad construction.
            if (check_clip)
            {
                const float pr = psp_ptank_quad_radius(hx, hy) + c_abs_sum;
                if (check_room && !s_room_cull.sphere_visible(p.x, p.y, p.z, pr)) continue;
                if (check_dd && s_draw_distance.sphere_outside_radial_limit(cx_cam, cz_cam, p.x, p.z, pr, dd_part_lim)) continue;
                const int cls = psp_ptank_classify_sphere_5plus1(fclip, fguard, p.x, p.y, p.z, pr);
                if (cls < 0) continue;
                if (__builtin_expect(check_occ && pr > 0.0f && pr <= 3.0f, 0) && !s_occluder_cull.sphere_visible(p.x, p.y, p.z, pr)) continue;
                quad_inside_guard = (cls == 1);
            }

            RwV3d raxis = cam_right;
            RwV3d uaxis = cam_up;
            float ang = has_rot ? *(const RwReal*)(c_rot.data + (size_t)i * (size_t)c_rot.stride) : pd.cRotate;
            if (fabsf(ang) > 1e-4f)
            {
                float sa, ca;
                psp_ptank_fast_sincos(ang, sa, ca);
                raxis.x = cam_right.x * ca - cam_up.x * sa;
                raxis.y = cam_right.y * ca - cam_up.y * sa;
                raxis.z = cam_right.z * ca - cam_up.z * sa;
                uaxis.x = cam_right.x * sa + cam_up.x * ca;
                uaxis.y = cam_right.y * sa + cam_up.y * ca;
                uaxis.z = cam_right.z * sa + cam_up.z * ca;
            }

            const float px = quad_inside_guard ? (p.x - cx_cam) : p.x;
            const float py = quad_inside_guard ? (p.y - cy_cam) : p.y;
            const float pz = quad_inside_guard ? (p.z - cz_cam) : p.z;
            const float x0 = -hx - ccx, x1 = hx - ccx;
            const float y0 = -hy - ccy, y1 = hy - ccy;

            corner[0].x = px + raxis.x * x0 + uaxis.x * y1; corner[0].y = py + raxis.y * x0 + uaxis.y * y1; corner[0].z = pz + raxis.z * x0 + uaxis.z * y1;
            corner[1].x = px + raxis.x * x1 + uaxis.x * y1; corner[1].y = py + raxis.y * x1 + uaxis.y * y1; corner[1].z = pz + raxis.z * x1 + uaxis.z * y1;
            corner[2].x = px + raxis.x * x0 + uaxis.x * y0; corner[2].y = py + raxis.y * x0 + uaxis.y * y0; corner[2].z = pz + raxis.z * x0 + uaxis.z * y0;
            corner[3].x = px + raxis.x * x1 + uaxis.x * y0; corner[3].y = py + raxis.y * x1 + uaxis.y * y0; corner[3].z = pz + raxis.z * x1 + uaxis.z * y0;
        }
        else
        {
            continue;
        }

        // UVs (0=TL, 1=TR, 2=BL, 3=BR)
        float dyn_u4[4], dyn_v4[4];
        const float* u4 = const_u4;
        const float* v4 = const_v4;
        if (has_uv4)
        {
            const RwTexCoords* uv = (const RwTexCoords*)(c_uv4.data + (size_t)i * (size_t)c_uv4.stride);
            for (int k = 0; k < 4; ++k) { dyn_u4[k] = uv[k].u; dyn_v4[k] = uv[k].v; }
            u4 = dyn_u4; v4 = dyn_v4;
        }
        else if (has_uv2)
        {
            const RwTexCoords* uv = (const RwTexCoords*)(c_uv2.data + (size_t)i * (size_t)c_uv2.stride);
            dyn_u4[0] = uv[0].u; dyn_v4[0] = uv[0].v;
            dyn_u4[1] = uv[1].u; dyn_v4[1] = uv[0].v;
            dyn_u4[2] = uv[0].u; dyn_v4[2] = uv[1].v;
            dyn_u4[3] = uv[1].u; dyn_v4[3] = uv[1].v;
            u4 = dyn_u4; v4 = dyn_v4;
        }

        // Emit 2 triangles: (0, 2, 1) and (1, 2, 3)
        if (quad_inside_guard)
        {
            // Corners are already camera-relative; emit 6 vertices directly into s_clip_buf.
            if (!fast_base)
            {
                ensure_clip_space(kFastBatchQuads * 6);
                fast_base = s_clip_buf + s_clip_used;
                fast_verts = 0;
            }
            BfVertex* dv = fast_base + fast_verts;
            dv[0].u = u4[0]; dv[0].v = v4[0]; dv[0].color = col4[0]; dv[0].x = corner[0].x; dv[0].y = corner[0].y; dv[0].z = corner[0].z;
            dv[1].u = u4[2]; dv[1].v = v4[2]; dv[1].color = col4[2]; dv[1].x = corner[2].x; dv[1].y = corner[2].y; dv[1].z = corner[2].z;
            dv[2].u = u4[1]; dv[2].v = v4[1]; dv[2].color = col4[1]; dv[2].x = corner[1].x; dv[2].y = corner[1].y; dv[2].z = corner[1].z;
            dv[3] = dv[2];
            dv[4] = dv[1];
            dv[5].u = u4[3]; dv[5].v = v4[3]; dv[5].color = col4[3]; dv[5].x = corner[3].x; dv[5].y = corner[3].y; dv[5].z = corner[3].z;
            fast_verts += 6;
            if (fast_verts >= kFastBatchQuads * 6)
            {
                flush_ptank_fast_batch(fast_base, fast_verts);
            }
        }
        else
        {
            ptank_emit_quad_slow(corner, col4, u4, v4, s_ptank_batch, batch_verts,
                                 fast_base, fast_verts, bmin_x, bmax_x, bmin_y, bmax_y,
                                 bmin_z, bmax_z, kSlowBatchQuads * 6);
        }
    }
    }

ptank_done:
    if (fast_verts >= 3)
    {
        flush_ptank_fast_batch(fast_base, fast_verts);
    }
    if (batch_verts >= 3)
    {
        flush_ptank_batch(s_ptank_batch, batch_verts, bmin_x, bmax_x, bmin_y, bmax_y, bmin_z, bmax_z);
    }

    s_cur_stats.ptank_draws++;
    s_cur_stats.ptank_particles += (uint32_t)count;

    // Restore render states (skip redundant calls)
    if (s_render_states[rwRENDERSTATECULLMODE] != prev_cull)
        psp_gu_render_state_set(rwRENDERSTATECULLMODE, prev_cull);
    if (s_render_states[rwRENDERSTATEZWRITEENABLE] != prev_zwrite)
        psp_gu_render_state_set(rwRENDERSTATEZWRITEENABLE, prev_zwrite);
    if (s_render_states[rwRENDERSTATEVERTEXALPHAENABLE] != prev_alpha)
        psp_gu_render_state_set(rwRENDERSTATEVERTEXALPHAENABLE, prev_alpha);
    if (s_render_states[rwRENDERSTATESRCBLEND] != prev_src)
        psp_gu_render_state_set(rwRENDERSTATESRCBLEND, prev_src);
    if (s_render_states[rwRENDERSTATEDESTBLEND] != prev_dst)
        psp_gu_render_state_set(rwRENDERSTATEDESTBLEND, prev_dst);
    psp_gu_render_state_set(rwRENDERSTATETEXTURERASTER, prev_raster);
    return atomic;
}

// ============================================================================
// Batched disco-floor renderer (BC05 / BC03 / BC02)
// Merges 2-triangle PSP1 v5 disco tiles sharing the same texture into 1 GU draw
// (plus a tiny clipped batch for tiles straddling the near/guard planes).
// ============================================================================
namespace {

enum {
    kDiscoFastMaxVerts = 1152, // 192 quad tiles x 6 verts (reuses s_world_tri_tmp[0..1151])
    kDiscoClipMaxVerts = 384   // 64 guard-straddling quad tiles x 6 verts (s_world_tri_tmp[1152..1535])
};

static size_t s_disco_fast_verts = 0;
static size_t s_disco_clip_verts = 0;
static unsigned s_disco_clip_gmask = 0u;
static const RwTexture* s_disco_tex = NULL;

static void flush_disco_batch()
{
    if (s_disco_fast_verts < 3u && s_disco_clip_verts < 3u)
    {
        s_disco_fast_verts = 0u;
        s_disco_clip_verts = 0u;
        s_disco_clip_gmask = 0u;
        s_disco_tex = NULL;
        return;
    }
    ensure_gu_list_space(16384u);
    clear_pending_rs_raster();
    bind_psp_raster_fast(s_disco_tex ? s_disco_tex->raster : NULL,
                         s_disco_tex ? s_disco_tex->filterAddressing : 0u);
    if (!s_bound_unbacked_raster)
    {
        if (__builtin_expect(s_hw_mod_enabled, 0)) disable_hw_modulate();
        if (s_disco_fast_verts >= 3u)
        {
            draw_world_triangles_clipped_masked(s_world_tri_tmp, s_disco_fast_verts, false, 0u);
        }
        if (s_disco_clip_verts >= 3u)
        {
            draw_world_triangles_clipped_masked(s_world_tri_tmp + kDiscoFastMaxVerts,
                                                s_disco_clip_verts, true,
                                                s_disco_clip_gmask ? s_disco_clip_gmask : 0x3Du);
        }
    }
    s_disco_fast_verts = 0u;
    s_disco_clip_verts = 0u;
    s_disco_clip_gmask = 0u;
    s_disco_tex = NULL;
}

} // namespace

int psp_gu_is_draw_distance_active(void)
{
    return s_draw_distance.active ? 1 : 0;
}

void psp_gu_disco_batch_begin(void)
{
    s_disco_fast_verts = 0u;
    s_disco_clip_verts = 0u;
    s_disco_clip_gmask = 0u;
    s_disco_tex = NULL;
}

int psp_gu_disco_batch_add(const void* atomic_ptr, const void* mat_ptr,
                           float sx, float sy, float sz, float y_offset,
                           float sph_x, float sph_y, float sph_z, float sph_r,
                           int alpha_override)
{
    if (!gu_is_main_cam_active() || s_rtt_raster || !atomic_ptr || !mat_ptr || s_inst_mod.active)
    {
        flush_disco_batch();
        return 0;
    }
    RpAtomic* atomic = (RpAtomic*)atomic_ptr;
    if (!atomic->geometry || (atomic->renderCallBack && atomic->renderCallBack != AtomicDefaultRenderCallBack))
    {
        flush_disco_batch();
        return 0;
    }
    PspGeometryWrap* gw = (PspGeometryWrap*)atomic->geometry;
    if (gw->skin)
    {
        flush_disco_batch();
        return 0;
    }
    const PspGuGeomData* gu = gw->psp_gu_data;
    if (!psp_gu_is_v24(gu) || gu->mesh_count != 1u ||
        gw->psp_gu_size < sizeof(PspGuGeomData) + sizeof(PspGuMeshEntry))
    {
        flush_disco_batch();
        return 0;
    }
    const uint8_t* base = (const uint8_t*)gu;
    const PspGuMeshEntry& e = *(const PspGuMeshEntry*)(base + sizeof(PspGuGeomData));
    const uint32_t vcnt = e.vertex_count;
    if (e.flags != 0u || vcnt < 3u || (vcnt % 3u) != 0u || vcnt > 96u ||
        e.vertex_offset > gw->psp_gu_size ||
        vcnt > (gw->psp_gu_size - e.vertex_offset) / sizeof(PspGuVertex24))
    {
        flush_disco_batch();
        return 0;
    }
    if (__builtin_expect(!gw->static_light_ready, 0))
    {
        prepare_static_lighting(gw);
    }

    const RpGeometry* geom = &gw->geom;
    const RpMaterial* mat = (geom->matList.materials && e.material_index < (uint32_t)geom->matList.numMaterials)
        ? geom->matList.materials[e.material_index] : NULL;
    const RwTexture* tex = mat ? mat->texture : NULL;

    uint32_t mr = 255u, mg = 255u, mb = 255u, ma = 255u;
    bool mod_rgb = false;
    bool mod_a = false;
    if (mat && ((geom->flags & rpGEOMETRYMODULATEMATERIALCOLOR) || alpha_override >= 0))
    {
        if (geom->flags & rpGEOMETRYMODULATEMATERIALCOLOR)
        {
            mr = mat->color.red;
            mg = mat->color.green;
            mb = mat->color.blue;
            mod_rgb = (mr != 255u || mg != 255u || mb != 255u);
            ma = mat->color.alpha;
        }
        if (alpha_override >= 0)
        {
            ma = (alpha_override > 255) ? 255u : (uint32_t)alpha_override;
        }
        mod_a = (ma != 255u);
    }

    // Classify tile sphere against the 5 guard planes (GE clips far plane in hardware).
    unsigned gmask = 0u;
    if (s_clip_planes_valid)
    {
        if (sph_r > 0.0f)
        {
            for (int pi = 0; pi < 6; ++pi)
            {
                if (pi == 1) continue;
                const BfPlane& gp = s_guard_planes[pi];
                const float d = gp.x * sph_x + gp.y * sph_y + gp.z * sph_z + gp.d;
                if (d < -sph_r) return 1; // outside guardband -> fully culled
                if (d < sph_r) gmask |= (1u << pi);
            }
        }
        else
        {
            gmask = 0x3Du;
        }
    }

    if ((s_disco_fast_verts || s_disco_clip_verts) && s_disco_tex != tex)
    {
        flush_disco_batch();
    }
    if (gmask == 0u)
    {
        if (s_disco_fast_verts + vcnt > kDiscoFastMaxVerts) flush_disco_batch();
    }
    else
    {
        if (s_disco_clip_verts + vcnt > kDiscoClipMaxVerts) flush_disco_batch();
    }
    s_disco_tex = tex;

    const RwMatrix* m = (const RwMatrix*)mat_ptr;
    float rx = m->right.x, ry = m->right.y, rz = m->right.z;
    float ux = m->up.x,    uy = m->up.y,    uz = m->up.z;
    float ax = m->at.x,    ay = m->at.y,    az = m->at.z;
    if (sx != 0.0f)
    {
        rx *= sx; ry *= sx; rz *= sx;
        ux *= sy; uy *= sy; uz *= sy;
        ax *= sz; ay *= sz; az *= sz;
    }
    const float px = m->pos.x;
    const float py = m->pos.y + y_offset;
    const float pz = m->pos.z;

    BfVertex* dst = (gmask == 0u)
        ? (s_world_tri_tmp + s_disco_fast_verts)
        : (s_world_tri_tmp + kDiscoFastMaxVerts + s_disco_clip_verts);
    const PspGuVertex24* src = (const PspGuVertex24*)(base + e.vertex_offset);

    if (!mod_rgb && !mod_a)
    {
        for (uint32_t i = 0; i < vcnt; ++i)
        {
            const PspGuVertex24& sv = src[i];
            BfVertex& dv = dst[i];
            dv.u = sv.u;
            dv.v = sv.v;
            dv.color = psp_pack_psp1_color(sv);
            dv.x = sv.x * rx + sv.y * ux + sv.z * ax + px;
            dv.y = sv.x * ry + sv.y * uy + sv.z * ay + py;
            dv.z = sv.x * rz + sv.y * uz + sv.z * az + pz;
        }
    }
    else if (!mod_rgb)
    {
        for (uint32_t i = 0; i < vcnt; ++i)
        {
            const PspGuVertex24& sv = src[i];
            BfVertex& dv = dst[i];
            dv.u = sv.u;
            dv.v = sv.v;
            const uint32_t a = div255_fast((uint32_t)sv.a * ma);
            dv.color = (uint32_t)sv.r | ((uint32_t)sv.g << 8) | ((uint32_t)sv.b << 16) | (a << 24);
            dv.x = sv.x * rx + sv.y * ux + sv.z * ax + px;
            dv.y = sv.x * ry + sv.y * uy + sv.z * ay + py;
            dv.z = sv.x * rz + sv.y * uz + sv.z * az + pz;
        }
    }
    else
    {
        for (uint32_t i = 0; i < vcnt; ++i)
        {
            const PspGuVertex24& sv = src[i];
            BfVertex& dv = dst[i];
            dv.u = sv.u;
            dv.v = sv.v;
            const uint32_t r = div255_fast((uint32_t)sv.r * mr);
            const uint32_t g = div255_fast((uint32_t)sv.g * mg);
            const uint32_t b = div255_fast((uint32_t)sv.b * mb);
            const uint32_t a = mod_a ? div255_fast((uint32_t)sv.a * ma) : (uint32_t)sv.a;
            dv.color = r | (g << 8) | (b << 16) | (a << 24);
            dv.x = sv.x * rx + sv.y * ux + sv.z * ax + px;
            dv.y = sv.x * ry + sv.y * uy + sv.z * ay + py;
            dv.z = sv.x * rz + sv.y * uz + sv.z * az + pz;
        }
    }

    if (gmask == 0u)
    {
        s_disco_fast_verts += vcnt;
    }
    else
    {
        s_disco_clip_verts += vcnt;
        s_disco_clip_gmask |= gmask;
    }
    return 1;
}

void psp_gu_disco_batch_end(void)
{
    flush_disco_batch();
}

int psp_gu_capture_screenshot(const char* path)
{
    if (!s_gu_initialized || !path) return 0;
    // Flush any pending async-presented frame so readback captures the latest rendered image.
    finish_async_present_if_pending();
    if (s_triple_buffer.enabled)
    {
        sceDisplayWaitVblankStart();
    }

    void* fb_addr = NULL;
    int buf_width = 0;
    int pixel_format = 0;
    if (sceDisplayGetFrameBuf(&fb_addr, &buf_width, &pixel_format, PSP_DISPLAY_SETBUF_IMMEDIATE) < 0 ||
        !fb_addr || buf_width < PSP_SCR_WIDTH)
    {
        return 0;
    }

    FILE* f = fopen(path, "wb");
    if (!f) return 0;

    uint8_t hdr[18];
    memset(hdr, 0, sizeof(hdr));
    hdr[2] = 2; // uncompressed true-color TGA
    hdr[12] = (uint8_t)(PSP_SCR_WIDTH & 0xFF);
    hdr[13] = (uint8_t)((PSP_SCR_WIDTH >> 8) & 0xFF);
    hdr[14] = (uint8_t)(PSP_SCR_HEIGHT & 0xFF);
    hdr[15] = (uint8_t)((PSP_SCR_HEIGHT >> 8) & 0xFF);
    hdr[16] = 24;
    hdr[17] = 0x20; // top-left origin
    fwrite(hdr, 1, sizeof(hdr), f);

    static uint8_t row_bgr[PSP_SCR_WIDTH * 3];
    for (int y = 0; y < PSP_SCR_HEIGHT; ++y)
    {
        if (pixel_format == PSP_DISPLAY_PIXEL_FORMAT_565)
        {
            const uint16_t* line = (const uint16_t*)((uintptr_t)fb_addr | 0x40000000u) + y * buf_width;
            for (int x = 0; x < PSP_SCR_WIDTH; ++x)
            {
                uint16_t px = line[x];
                uint8_t r = (uint8_t)((px & 0x1Fu) << 3);
                uint8_t g = (uint8_t)(((px >> 5) & 0x3Fu) << 2);
                uint8_t b = (uint8_t)(((px >> 11) & 0x1Fu) << 3);
                row_bgr[x * 3 + 0] = b | (b >> 5);
                row_bgr[x * 3 + 1] = g | (g >> 6);
                row_bgr[x * 3 + 2] = r | (r >> 5);
            }
        }
        else if (pixel_format == PSP_DISPLAY_PIXEL_FORMAT_5551)
        {
            const uint16_t* line = (const uint16_t*)fb_addr + y * buf_width;
            for (int x = 0; x < PSP_SCR_WIDTH; ++x)
            {
                uint16_t px = line[x];
                uint8_t r = (uint8_t)((px & 0x1Fu) << 3);
                uint8_t g = (uint8_t)(((px >> 5) & 0x1Fu) << 3);
                uint8_t b = (uint8_t)(((px >> 10) & 0x1Fu) << 3);
                row_bgr[x * 3 + 0] = b | (b >> 5);
                row_bgr[x * 3 + 1] = g | (g >> 5);
                row_bgr[x * 3 + 2] = r | (r >> 5);
            }
        }
        else
        {
            const uint32_t* line = (const uint32_t*)fb_addr + y * buf_width;
            for (int x = 0; x < PSP_SCR_WIDTH; ++x)
            {
                uint32_t px = line[x];
                row_bgr[x * 3 + 0] = (uint8_t)((px >> 16) & 0xFFu); // B
                row_bgr[x * 3 + 1] = (uint8_t)((px >> 8) & 0xFFu);  // G
                row_bgr[x * 3 + 2] = (uint8_t)(px & 0xFFu);         // R
            }
        }
        fwrite(row_bgr, 1, sizeof(row_bgr), f);
    }

    fclose(f);
    platform_log("psp_gu_capture_screenshot: wrote '%s' (%dx%d)", path, PSP_SCR_WIDTH, PSP_SCR_HEIGHT);
    return 1;
}

} // extern "C"
