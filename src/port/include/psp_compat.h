#pragma once

#include <stddef.h>
#include <stdint.h>
#include <math.h>
#include <strings.h>
#include <cmath>

namespace std
{
using ::sqrtf;
using ::sinf;
using ::cosf;
using ::tanf;
using ::powf;

inline float fabsf(float x) { return ::fabsf(x); }
float floorf(float x);
float ceilf(float x);
float asinf(float x);
float acosf(float x);
float expf(float x);
float atanf(float x);
float atan2f(float y, float x);
float fmodf(float x, float y);
float logf(float x);
} // namespace std

#ifndef GX_NEVER
typedef enum _GXCompare
{
    GX_NEVER = 0,
    GX_LESS = 1,
    GX_EQUAL = 2,
    GX_LEQUAL = 3,
    GX_GREATER = 4,
    GX_NEQUAL = 5,
    GX_GEQUAL = 6,
    GX_ALWAYS = 7
} GXCompare;
#endif

#ifndef GX_AOP_AND
typedef enum _GXAlphaOp
{
    GX_AOP_AND = 0,
    GX_AOP_OR = 1,
    GX_AOP_XOR = 2,
    GX_AOP_XNOR = 3
} GXAlphaOp;
#endif

// PSP is little-endian MIPS (matching PS2 SLUS-20680 asset payloads).
// Do NOT define GAMECUBE so xbinio.cpp compiles with ENDIAN == LITTLE_ENDIAN
// and swaps big-endian HIP container headers automatically.
#define BFBB_PSP_PORT 1
#define TL_CACHE_COUNT 4
#define AT_ADDRESS(x)
#define ATTRIBUTE_ALIGN(x) __attribute__((aligned(x)))
#define DECL_SECTION(x)
#define __declspec(x)
#define __option(x) 0

#ifndef FABS
#define FABS(x) fabsf(x)
#endif

#ifndef HALF_PI
#define HALF_PI 1.5707963267948966f
#endif

#ifndef stricmp
#define stricmp strcasecmp
#endif

#ifndef strcmpi
#define strcmpi strcasecmp
#endif

#ifndef strnicmp
#define strnicmp strncasecmp
#endif

extern "C" {
static inline double __fabs(double x) { return fabs(x); }
static inline float __fabsf(float x) { return fabsf(x); }
static inline double __fnabs(double x) { return -fabs(x); }
static inline float __fnabsf(float x) { return -fabsf(x); }
static inline double __frsqrte(double x) { return (double)(1.0f / sqrtf((float)x)); }
static inline float __fres(float x) { return 1.0f / x; }
static inline int __cntlzw(unsigned int x) { return x ? __builtin_clz(x) : 32; }
static inline float __fmadds(float a, float b, float c) { return a * b + c; }
static inline float __fmsubs(float a, float b, float c) { return a * b - c; }
static inline float __fnmadds(float a, float b, float c) { return -(a * b + c); }
static inline float __fnmsubs(float a, float b, float c) { return -(a * b - c); }
static inline double __fmadd(double a, double b, double c) { return a * b + c; }
static inline double __fmsub(double a, double b, double c) { return a * b - c; }
static inline double __fnmadd(double a, double b, double c) { return -(a * b + c); }
static inline double __fnmsub(double a, double b, double c) { return -(a * b - c); }
void psp_port_on_boot_hip_missing(void);
void psp_port_on_scene_loaded(unsigned int scene_id);
void psp_port_scene_checkpoint(const char* stage, unsigned int count);
int psp_port_on_game_frame(void);
int psp_port_should_exit(void);
void psp_port_log_exit_step(const char* step);
int psp_port_has_scene(unsigned int scene_id);
int psp_port_has_menu_scene(void);
void psp_port_profile_phase(int phase);
void psp_port_profile_sub(int slot);
void psp_port_world_render_begin(void);
void psp_port_world_render_end(void);
void psp_port_sky_projection(int extend);
unsigned psp_port_prop_render_flags(int during_render);
int psp_port_can_use_prop_lod(const void* base_atomic, const void* lod_atomic);
void psp_port_count_early_prop_lod(void);
void psp_port_count_pickup_cull(void);
int psp_port_defer_model_eval(const void* model_ptr, float x, float y, float z, float radius, unsigned int entity_id);
void psp_port_mark_deferred_eval(const void* model_ptr);
int psp_port_consume_deferred_eval(const void* model_ptr);
void psp_port_note_anim_skip_hier(const void* hier_mats);
void psp_port_note_anim_throttle_hier(const void* hier_mats);
int psp_port_npc_update_mode(float nx, float ny, float nz, float radius,
                             float px, float py, float pz,
                             unsigned int entity_id, unsigned int num_updates,
                             int is_culled, float elapsed_sec);
int psp_port_tiki_far_cull_active(void);
int psp_port_skip_subpixel_prop(float x, float y, float z, float radius, int was_hidden);
int psp_port_is_draw_distance_scene(void);
int psp_gu_is_draw_distance_active(void);
int psp_gu_is_crowd_mode(void);
int psp_gu_atomic_is_skinned(const void* atomic_ptr);
void psp_gu_disco_batch_begin(void);
int psp_gu_disco_batch_add(const void* atomic_ptr, const void* mat_ptr,
                           float sx, float sy, float sz, float y_offset,
                           float sph_x, float sph_y, float sph_z, float sph_r,
                           int alpha_override);
void psp_gu_disco_batch_end(void);
int psp_port_simp_is_merged(unsigned int asset_id);
void psp_env_on_jsp_destroy(const void* jsp);
int psp_gu_sphere_visible(float x, float y, float z, float r);
void psp_imodel_expect_bucket_orig(const void* orig_atomic);
int psp_imodel_mat_dirty(void);
int psp_port_profile_hide_alpha_bucket(void);
int psp_port_particle_kind(unsigned int system_id);
int psp_port_shiny_particle_kind(void);
int psp_port_particle_begin(int kind, int particles, uint64_t* start);
void psp_port_particle_end(int kind, uint64_t start);
void psp_port_trace_player_talk(const char* event, unsigned int sound, int anim, float time, float jaw);
void psp_port_trace_dialogue_sound(unsigned int sound, unsigned int speaker, int anim, const char* route);
extern int g_psp_vfpu_enabled;
int psp_vfpu_xmat4x3_mul(void* o, const void* a, const void* b);
}

#ifndef TRUE
#define TRUE 1
#endif
#ifndef FALSE
#define FALSE 0
#endif
