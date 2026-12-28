#include "zGlobals.h"
#include "zMain.h"
#include "zScene.h"
#include "iTime.h"
#include "iSystem.h"
#include "xJSP.h"
#include "xMemMgr.h"
#include "xPad.h"
#include "rw_psp_internal.h"
#include "psp_frame_timing.h"
#include "psp_bubble_bounce.h"
#include "psp_shadow.h"
#include "psp_prop_lod.h"
#include "psp_detail_profile.h"
#include "psp_vfpu.h"
#include "psp_scratchpad.h"
#include "psp_mipmaps.h"
#include "psp_me_mist.h"
#include "psp_edram.h"
#include "psp_localization.h"

extern "C" {
#include "platform.h"
}

int g_psp_detail_prof_active = 0;

#include <pspkernel.h>
#include <pspdebug.h>
#include <pspdisplay.h>
#include <psppower.h>
#include <pspctrl.h>
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Suppress libstdc++'s ~80-120 KiB __gnu_cxx::__verbose_terminate_handler / demangler
// pulled in via static libstdc++ when compiling with -fno-exceptions.
namespace __gnu_cxx
{
void __verbose_terminate_handler()
{
    abort();
}
}

PSP_MODULE_INFO("BFBB PSP Port", PSP_MODULE_USER, 0, 2);
PSP_MAIN_THREAD_ATTR(THREAD_ATTR_USER | THREAD_ATTR_VFPU);
PSP_HEAP_SIZE_KB(-2048);

extern "C" bool psp_port_exit_requested(void);
extern S32 zcam_fly;
extern xMemHeap_tag gxHeap[3];

namespace
{
bool s_autoexit_enabled = false;
bool s_dialogue_trace = false;
bool s_render_profile_enabled = false;
bool s_profile_hide_alpha_bucket;
unsigned s_prop_render_flags;
static bool s_frame_effects_enabled;
static unsigned s_hidden_particle_effects;
static BfbbFrameEffects s_frame_effects = {};

extern "C" int psp_port_particle_kind(unsigned int system_id)
{
    switch (system_id)
    {
    case 0x2AB73405u: return BFBB_FX_WATERFALL_MIST; // JF01 STEAM SYS
    case 0x93502D24u: // PARSYS_SHRAP_ALLROBOTS
    case 0x40F8E85Bu: return BFBB_FX_ROBOT_SMOKE; // PARSYS_SHRAP_ALLROBOTS_TRAIL
    case 0x5EED4EE0u: return BFBB_FX_SHINY_SPARKLES; // non-PTank fallback
    default: return -1;
    }
}

extern "C" int psp_port_shiny_particle_kind(void)
{
    return BFBB_FX_SHINY_SPARKLES;
}

extern "C" int psp_port_particle_begin(int kind, int particles, uint64_t* start)
{
    *start = 0;
    if (kind < 0 || kind >= BFBB_FX_COUNT) return 1;
    const bool visible = (s_hidden_particle_effects & (1u << kind)) == 0;
    if (s_frame_effects_enabled)
    {
        if (particles > 0) s_frame_effects.particles[kind] += (unsigned)particles;
        if (visible) *start = platform_time_us();
    }
    return visible;
}

extern "C" void psp_port_particle_end(int kind, uint64_t start)
{
    if (start) s_frame_effects.draw_us[kind] += (unsigned)(platform_time_us() - start);
}
unsigned s_autoexit_frames = 60;
unsigned s_autoexit_seconds = 0;
uint64_t s_autoexit_start_us = 0;
bool s_debug_screen_ready = false;
int s_should_exit = 0;
unsigned s_boot_hook_calls = 0;
unsigned s_scene_load_count = 0;
unsigned s_game_frames = 0;
uint64_t s_prev_frame_us = 0;
uint64_t s_phase_ts[6] = { 0, 0, 0, 0, 0, 0 };
uint32_t s_phase_upd_us = 0;
uint32_t s_phase_plyr_us = 0;
uint32_t s_phase_cam_us = 0;
uint32_t s_phase_rnd_us = 0;
uint32_t s_phase_show_us = 0;
uint64_t s_sub_ts[24] = {};
uint32_t s_sub_us[24] = {};
uint32_t s_dp_us[PSP_DP_COUNT] = {};
uint32_t s_dp_cnt[PSP_DC_COUNT] = {};
char s_scene_tag[8] = "NONE";

bool check_autoexit_marker()
{
    FILE* f = fopen("autoexit.txt", "rb");
    if (!f) return false;
    char buf[32] = {};
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    buf[n] = '\0';
    fclose(f);
    unsigned parsed = 0;
    if (sscanf(buf, "seconds=%u", &parsed) == 1 && parsed >= 10 && parsed <= 3600)
    {
        s_autoexit_seconds = parsed;
        return true;
    }
    if (sscanf(buf, "%u", &parsed) == 1 && parsed >= 10 && parsed <= 36000)
    {
        s_autoexit_frames = parsed;
    }
    return true;
}

void format_scene_tag(unsigned int sid, char out[8])
{
    out[0] = (char)((sid >> 24) & 0xFF);
    out[1] = (char)((sid >> 16) & 0xFF);
    out[2] = (char)((sid >> 8) & 0xFF);
    out[3] = (char)(sid & 0xFF);
    out[4] = '\0';
}

void ensure_debug_screen()
{
    if (!s_debug_screen_ready)
    {
        pspDebugScreenInit();
        pspDebugScreenClear();
        s_debug_screen_ready = true;
    }
}
} // namespace

extern "C" int psp_port_should_exit(void)
{
    return s_should_exit || !platform_running() || psp_port_exit_requested() ? 1 : 0;
}

extern "C" void psp_port_log_exit_step(const char* step)
{
    if (psp_port_should_exit())
    {
        platform_set_gameplay_log_defer(0);
        platform_log("ExitStep: %s", step ? step : "?");
    }
}

extern "C" void psp_port_trace_player_talk(const char* event, unsigned int sound, int anim, float time, float jaw)
{
    if (!s_dialogue_trace) return;
    static float last_time = -1.0f;
    if (!strcmp(event, "sample") && time >= last_time && time - last_time < 0.2f) return;
    last_time = time;
    xAnimSingle* single = globals.player.ent.model && globals.player.ent.model->Anim ? globals.player.ent.model->Anim->Single : NULL;
    xAnimState* state = single ? single->State : NULL;
    xAnimFile* data = state ? state->Data : NULL;
    platform_log("PlayerTalk %s frame=%u scene=%s sound=%08X anim=%d time=%.3f jaw=%.3f state=%s lerp=%.3f/%.3f file=%s dims=%u/%u flags=%X ctrl=%X",
                 event, s_game_frames, s_scene_tag, sound, anim, (double)time, (double)jaw,
                 state ? state->Name : "NULL", single ? (double)single->BilinearLerp[0] : 0.0,
                 single ? (double)single->BilinearLerp[1] : 0.0,
                 data ? data->Name : "NULL", data ? data->NumAnims[0] : 0,
                 data ? data->NumAnims[1] : 0, data ? data->FileFlags : 0,
                 globals.player.ControlOff);
}

extern "C" void psp_port_trace_dialogue_sound(unsigned int sound, unsigned int speaker, int anim, const char* route)
{
    if (s_dialogue_trace)
        platform_log("DialogueSound frame=%u scene=%s sound=%08X speaker=%08X anim=%d route=%s",
                     s_game_frames, s_scene_tag, sound, speaker, anim, route);
}

extern "C" int psp_port_has_scene(unsigned int scene_id)
{
    char tag[8];
    format_scene_tag(scene_id, tag);
    if (tag[0] == '\0' || tag[1] == '\0' || tag[2] == '\0' || tag[3] == '\0')
    {
        return 0;
    }
    char path_sub[32];
    char path_flat[32];
    snprintf(path_sub, sizeof(path_sub), "%c%c/%s.HIP", tag[0], tag[1], tag);
    snprintf(path_flat, sizeof(path_flat), "%s.HIP", tag);
    const char* candidates[2] = { path_sub, path_flat };
    for (unsigned i = 0; i < 2; ++i)
    {
        FILE* f = fopen(candidates[i], "rb");
        if (f)
        {
            fclose(f);
            return 1;
        }
    }
    return 0;
}

extern "C" int psp_port_has_menu_scene(void)
{
    return psp_port_has_scene('MNU3');
}

extern "C" uint64_t psp_dp_now_us(void)
{
    return platform_time_us();
}

extern "C" void psp_dp_add_us(int slot, uint64_t start_us)
{
    if (!g_psp_detail_prof_active || (unsigned)slot >= PSP_DP_COUNT) return;
    uint64_t now = platform_time_us();
    s_dp_us[slot] += (now >= start_us) ? (uint32_t)(now - start_us) : 0u;
}

extern "C" void psp_dp_inc(int counter)
{
    if (!g_psp_detail_prof_active || (unsigned)counter >= PSP_DC_COUNT) return;
    ++s_dp_cnt[counter];
}

static bool s_prof_this_frame = true;

extern "C" void psp_port_profile_phase(int phase)
{
    if (phase < 0 || phase >= 6) return;
    const bool detailed = s_prof_this_frame || s_render_profile_enabled;
    if (phase == 0)
    {
        if (g_psp_detail_prof_active)
        {
            memset(s_dp_us, 0, sizeof(s_dp_us));
            memset(s_dp_cnt, 0, sizeof(s_dp_cnt));
        }
        if (detailed)
        {
            memset(s_sub_ts, 0, sizeof(s_sub_ts));
            memset(s_sub_us, 0, sizeof(s_sub_us));
        }
    }
    if (phase != 0 && phase != 5 && !detailed) return;
    uint64_t now = platform_time_us();
    s_phase_ts[phase] = now;
    if (phase == 5 && detailed)
    {
        s_phase_upd_us  = (s_phase_ts[1] >= s_phase_ts[0]) ? (uint32_t)(s_phase_ts[1] - s_phase_ts[0]) : 0u;
        s_phase_plyr_us = (s_phase_ts[2] >= s_phase_ts[1]) ? (uint32_t)(s_phase_ts[2] - s_phase_ts[1]) : 0u;
        s_phase_cam_us  = (s_phase_ts[3] >= s_phase_ts[2]) ? (uint32_t)(s_phase_ts[3] - s_phase_ts[2]) : 0u;
        s_phase_rnd_us  = (s_phase_ts[4] >= s_phase_ts[3]) ? (uint32_t)(s_phase_ts[4] - s_phase_ts[3]) : 0u;
        s_phase_show_us = (s_phase_ts[5] >= s_phase_ts[4]) ? (uint32_t)(s_phase_ts[5] - s_phase_ts[4]) : 0u;
    }
}

// Sub-phase profiler markers:
// Update: 0=before_npc (stores upre vs phase_ts[0]), 1=after_npc, 2=after_cull, 3=after_loop,
//         4=after_simp_custom, 5=after_climate, 6=after_zfx, 7=after_ptank
// Render: 8=start_env, 9=after_env, 10=after_simp, 11=after_ents, 12=after_bop, 13=after_shad, 14=after_bal, 15=after_post
// Optional render profile: 16=before_alpha_bucket, 17=after_alpha_bucket.
extern "C" void psp_port_profile_sub(int slot)
{
    if (slot < 0 || slot >= 24) return;
    if (slot >= 16)
    {
        if (!s_render_profile_enabled) return;
    }
    else if (!s_prof_this_frame && !s_render_profile_enabled)
    {
        return;
    }
    uint64_t now = platform_time_us();
    if (slot == 16 || slot == 17) psp_gu_profile_alpha_bucket(slot == 17);
    s_sub_ts[slot] = now;
    if (slot == 0)
    {
        s_sub_us[0] = (now >= s_phase_ts[0]) ? (uint32_t)(now - s_phase_ts[0]) : 0u;
    }
    else if (slot >= 1 && slot <= 7)
    {
        s_sub_us[slot] = (s_sub_ts[slot - 1] && now >= s_sub_ts[slot - 1]) ? (uint32_t)(now - s_sub_ts[slot - 1]) : 0u;
    }
    else if ((slot >= 9 && slot <= 15) || slot == 17)
    {
        s_sub_us[slot] = (s_sub_ts[slot - 1] && now >= s_sub_ts[slot - 1]) ? (uint32_t)(now - s_sub_ts[slot - 1]) : 0u;
    }
}

extern "C" int psp_port_profile_hide_alpha_bucket(void)
{
    return s_profile_hide_alpha_bucket;
}

extern "C" __attribute__((optimize("Os")))
void psp_port_scene_checkpoint(const char* stage, unsigned int count)
{
    platform_set_gameplay_log_defer(0);
    BfbbMemory mem = platform_memory();
    struct mallinfo mi = mallinfo();
    U32 h0 = (gxHeap[0].state_idx < 16) ? gxHeap[0].state[gxHeap[0].state_idx].used : 0;
    U32 h1 = (gxHeap[1].state_idx < 16) ? gxHeap[1].state[gxHeap[1].state_idx].used : 0;
    U32 h2 = (gxHeap[2].state_idx < 16) ? gxHeap[2].state[gxHeap[2].state_idx].used : 0;
    platform_log("zSceneInit[%s]: n=%u xmem=%lu/%lu/%luKiB arena=%dKiB uord=%dKiB live=%luKiB kfree=%luKiB",
                 stage ? stage : "?",
                 count,
                 (unsigned long)(h0 / 1024U),
                 (unsigned long)(h1 / 1024U),
                 (unsigned long)(h2 / 1024U),
                 mi.arena / 1024,
                 mi.uordblks / 1024,
                 (unsigned long)(mem.tracked_live / 1024U),
                 (unsigned long)(mem.kernel_free / 1024U));
}

extern "C" void psp_port_world_render_begin(void)
{
    const bool cave = psp_draw_distance_is_cave_scene(s_scene_tag);
    const RwRGBA& c = globals.fog.fogcolor;
    const uint32_t color = (globals.fog.type != rwFOGTYPENAFOGTYPE)
        ? (0xFF000000u | ((uint32_t)c.red << 16) | ((uint32_t)c.green << 8) | c.blue)
        : (cave ? (uint32_t)PSP_CAVE_FOG_ARGB : 0u);
    const bool eligible = psp_draw_distance_scene(s_scene_tag) && !zcam_fly;
    psp_gu_set_distance_full_bg(cave ? 1 : 0);
    psp_gu_world_distance_begin(eligible, color);
    psp_gu_room_cull_begin(s_scene_tag, !zcam_fly);
    psp_gu_occluder_cull_begin(s_scene_tag, !zcam_fly);
    psp_gu_kitchen_portals_begin(s_scene_tag, !zcam_fly);
}

extern "C" void psp_port_world_render_end(void)
{
    psp_gu_kitchen_portals_end();
    psp_gu_occluder_cull_end();
    psp_gu_room_cull_end();
    psp_gu_world_distance_end();
}

extern "C" void psp_port_sky_projection(int extend)
{
    if (strcmp(s_scene_tag, "GL03") == 0) psp_gu_sky_projection(extend != 0);
}

extern "C" unsigned psp_port_prop_render_flags(int during_render)
{
    return s_prop_render_flags && (!during_render ||
           (!zcam_fly && !psp_cutscene_is_active() && !psp_camera_is_convers())) ?
           s_prop_render_flags : 0;
}

extern "C" int psp_port_is_draw_distance_scene(void)
{
    if (globals.sceneCur && globals.sceneCur->sceneID)
    {
        char tag[8];
        format_scene_tag(globals.sceneCur->sceneID, tag);
        return psp_draw_distance_scene(tag) ? 1 : 0;
    }
    return psp_draw_distance_scene(s_scene_tag) ? 1 : 0;
}

extern "C" int psp_port_get_player_pos(float* out_x, float* out_y, float* out_z)
{
    if (zcam_fly || !globals.player.ent.frame) return 0;
    if (out_x) *out_x = globals.player.ent.frame->mat.pos.x;
    if (out_y) *out_y = globals.player.ent.frame->mat.pos.y;
    if (out_z) *out_z = globals.player.ent.frame->mat.pos.z;
    return 1;
}

extern "C" int psp_port_tiki_far_cull_active(void)
{
    return (psp_draw_distance_scene(s_scene_tag) && !zcam_fly && !psp_cutscene_is_active()) ? 1 : 0;
}

extern "C" __attribute__((optimize("Os"))) void psp_port_on_scene_loaded(unsigned int scene_id)
{
    ++s_scene_load_count;
    psp_gu_on_scene_change();
    psp_model_on_scene_change();
    platform_probe_heap();
    platform_input_replay_start();
    if (!s_autoexit_start_us) s_autoexit_start_us = platform_time_us();
    s_game_frames = 0;
    psp_gu_set_perf_sample(0);
    s_prev_frame_us = platform_time_us();
    format_scene_tag(scene_id, s_scene_tag);
    const bool is_slide = psp_draw_distance_is_slide_scene(s_scene_tag);
    psp_gu_set_scene_slide_mode(is_slide ? 1 : 0);
    psp_gu_set_scene_draw_floor(psp_draw_distance_scene_floor(s_scene_tag));
    psp_gu_set_scene_draw_default_cap(psp_draw_distance_scene_default_cap(s_scene_tag));
    psp_quick_menu_set_scene(s_scene_tag, psp_draw_distance_scene(s_scene_tag) ? 1 : 0);

    zScene* sc = globals.sceneCur;
    U32 num_base = sc ? sc->num_base : 0;
    U32 num_upd = sc ? sc->num_update_base : 0;
    U32 n_trigs = sc ? sc->num_trigs : 0;
    U32 n_stats = sc ? sc->num_stats : 0;
    U32 n_dyns = sc ? sc->num_dyns : 0;
    U32 n_npcs = sc ? sc->num_npcs : 0;
    U32 jsp_nodes = 0;
    U32 coll_tris = 0;
    U32 strip_verts = 0;
    int jsp_atomics = 0;

    if (sc && sc->env && sc->env->geom && sc->env->geom->jsp)
    {
        xJSPHeader* jsp = sc->env->geom->jsp;
        const xJSPHeaderGC* gc = (const xJSPHeaderGC*)jsp;
        jsp_nodes = jsp->jspNodeCount;
        coll_tris = jsp->colltree ? jsp->colltree->numTriangles : 0;
        strip_verts = gc->stripVecCount;
        jsp_atomics = jsp->clump ? (int)RpClumpGetNumAtomics(jsp->clump) : 0;
    }

    platform_set_gameplay_log_defer(0);
    uint32_t txds = 0, clumps = 0, geoms = 0, skins = 0;
    psp_rw_get_loader_stats(&txds, &clumps, &geoms, &skins);
    uint32_t skin_baked = 0, skin_built = 0;
    psp_gu_get_skin_prewarm_stats(&skin_baked, &skin_built);
    BfbbMemory mem = platform_memory();

    platform_log(
        "Stage 2 scene loaded: scene=%s base=%u upd=%u (trigs=%u stats=%u dyns=%u npcs=%u) "
        "jsp_atomics=%d jsp_nodes=%u coll_tris=%u strip_verts=%u "
        "rw(txd=%u clump=%u geom=%u skin=%u prewarm=%u/%u) "
        "ram(free=%luKiB live=%luKiB peak=%luKiB)",
        s_scene_tag,
        (unsigned)num_base, (unsigned)num_upd,
        (unsigned)n_trigs, (unsigned)n_stats, (unsigned)n_dyns, (unsigned)n_npcs,
        jsp_atomics, (unsigned)jsp_nodes, (unsigned)coll_tris, (unsigned)strip_verts,
        (unsigned)txds, (unsigned)clumps, (unsigned)geoms, (unsigned)skins,
        (unsigned)skin_baked, (unsigned)skin_built,
        (unsigned long)(mem.kernel_free / 1024U),
        (unsigned long)(mem.tracked_live / 1024U),
        (unsigned long)(mem.tracked_peak / 1024U));
    platform_flush_logs();
}

extern "C" __attribute__((optimize("Os"))) int psp_port_on_game_frame(void)
{
    const unsigned kAutoExitFrames = s_autoexit_frames;
    if (s_game_frames == 3u && !s_autoexit_enabled)
    {
        platform_set_gameplay_log_defer(1);
    }
    uint64_t now_us = platform_time_us();
    uint64_t interval_us = (s_prev_frame_us > 0) ? (now_us - s_prev_frame_us) : 16667ULL;
    s_prev_frame_us = now_us;
    psp_gu_set_anim_lod_distant(interval_us <= 85000ULL ? 1 : 0);

    PspGuFrameStats gstats;
    psp_gu_get_frame_stats(&gstats);
    const unsigned shot_frame = (kAutoExitFrames > 120) ? (kAutoExitFrames - 40) : 30;
    const bool log_this_frame =
        (s_game_frames == 1 || s_game_frames == 5 || s_game_frames == 30 || s_game_frames == 120 ||
         (s_game_frames > 120 && s_game_frames % 300 == 0) ||
         (s_autoexit_enabled && s_game_frames == shot_frame) || gstats.skin_profile.sampled);
    static BfbbMemory s_cached_mem = {};
    static bool s_cached_mem_valid = false;
    if (!s_cached_mem_valid || log_this_frame || (s_game_frames % 60u == 0u))
    {
        s_cached_mem = platform_memory();
        s_cached_mem_valid = true;
    }
    const BfbbMemory mem = s_cached_mem;
    const uint64_t cpu_us = psp_frame_cpu_us(s_phase_ts[0], s_phase_ts[5],
                                            gstats.gpu_wait_us, gstats.vblank_wait_us);
    psp_quick_menu_note_cpu_us((uint32_t)cpu_us);
    psp_gu_update_adaptive_draw_distance((uint32_t)(cpu_us + gstats.gpu_wait_us));
    PspCollideStats cstats;
    psp_collide_get_stats(&cstats);

    if (s_autoexit_enabled && s_game_frames == shot_frame && psp_gu_is_active())
    {
        psp_gu_capture_screenshot("screenshot.tga");
    }

    if (log_this_frame)
    {
        float px = 0.0f, py = 0.0f, pz = 0.0f;
        if (globals.player.ent.frame)
        {
            px = globals.player.ent.frame->mat.pos.x;
            py = globals.player.ent.frame->mat.pos.y;
            pz = globals.player.ent.frame->mat.pos.z;
        }
        U32 c0_flags = 0, c0_oid = 0;
        float c0_dist = 0.0f;
        if (globals.player.ent.collis)
        {
            c0_flags = globals.player.ent.collis->colls[0].flags;
            c0_oid = globals.player.ent.collis->colls[0].oid;
            c0_dist = globals.player.ent.collis->colls[0].dist;
        }
        uint32_t upost4_us = (s_phase_ts[1] >= s_sub_ts[7]) ? (uint32_t)(s_phase_ts[1] - s_sub_ts[7]) : 0u;
        platform_log(
            "Stage 3 GU frame=%u scene=%s gu(frames=%u draws=%u culled=%u tris=%u fast=%u sclip=%u ccul=%u clipped=%u skinned=%u hwskin=%u uvanim=%u flush=%u im2d=%u im3d=%u ptank=%u/%u near=%.2f gpuw=%uus) "
            "prof_us(tot=%u upd=%u plyr=%u cam=%u rnd=%u show=%u skin=%u clip=%u cpu=%u vblank=%u) "
            "sub_us(upre=%u unpc=%u ucull=%u uloop=%u usimp=%u uclim=%u uzfx=%u uptnk=%u uend=%u | renv=%u rsimp=%u rents=%u rbop=%u rshad=%u rbal=%u rpost=%u) "
            "coll(envS=%u/%u modS=%u/%u envR=%u/%u modR=%u/%u c0=0x%X/oid=%u/d=%.2f ctrlOff=0x%X) "
            "player=(%.2f,%.2f,%.2f) ram_free=%luKiB",
            s_game_frames, s_scene_tag,
            (unsigned)gstats.frames, (unsigned)gstats.draws, (unsigned)gstats.culled,
            (unsigned)gstats.submitted_tris, (unsigned)gstats.static_fast_tris,
            (unsigned)gstats.static_clip_tris, (unsigned)gstats.chunk_culled_tris,
            (unsigned)gstats.clipped_tris, (unsigned)gstats.skinned_draws,
            (unsigned)gstats.hw_skinned_draws, (unsigned)gstats.anim_uv_draws,
            (unsigned)gstats.midframe_flushes, (unsigned)gstats.im2d_draws, (unsigned)gstats.im3d_draws,
            (unsigned)gstats.ptank_draws, (unsigned)gstats.ptank_particles,
            (double)gstats.near_z, (unsigned)gstats.gpu_wait_us,
            (unsigned)interval_us, (unsigned)s_phase_upd_us, (unsigned)s_phase_plyr_us,
            (unsigned)s_phase_cam_us, (unsigned)s_phase_rnd_us, (unsigned)s_phase_show_us,
            (unsigned)gstats.skin_us, (unsigned)gstats.clip_us,
            (unsigned)cpu_us, (unsigned)gstats.vblank_wait_us,
            (unsigned)s_sub_us[0], (unsigned)s_sub_us[1], (unsigned)s_sub_us[2], (unsigned)s_sub_us[3],
            (unsigned)s_sub_us[4], (unsigned)s_sub_us[5], (unsigned)s_sub_us[6], (unsigned)s_sub_us[7],
            (unsigned)upost4_us,
            (unsigned)s_sub_us[9], (unsigned)s_sub_us[10], (unsigned)s_sub_us[11], (unsigned)s_sub_us[12],
            (unsigned)s_sub_us[13], (unsigned)s_sub_us[14], (unsigned)s_sub_us[15],
            (unsigned)cstats.env_sphere_hits, (unsigned)cstats.env_sphere_queries,
            (unsigned)cstats.model_sphere_hits, (unsigned)cstats.model_sphere_queries,
            (unsigned)cstats.env_ray_hits, (unsigned)cstats.env_ray_queries,
            (unsigned)cstats.model_ray_hits, (unsigned)cstats.model_ray_queries,
            (unsigned)c0_flags, (unsigned)(c0_oid & 0xFFFFu), (double)c0_dist,
            (unsigned)globals.player.ControlOff,
            (double)px, (double)py, (double)pz,
            (unsigned long)(mem.kernel_free / 1024U));
        platform_log("DrawDistance frame=%u scene=%s cap=%.1f sphere_rejects=%u",
            s_game_frames, s_scene_tag, (double)gstats.draw_distance, gstats.distance_sphere_rejects);
        platform_log("VramCache frame=%u scene=%s hits=%u misses=%u evicts=%u bytes=%u/%u peak=%u main_ram_draws=%u oversized=%u avoided_searches=%u",
            s_game_frames, s_scene_tag,
            (unsigned)gstats.vram_hits, (unsigned)gstats.vram_misses, (unsigned)gstats.vram_evicts,
            (unsigned)gstats.vram_bytes, (unsigned)gstats.vram_budget_bytes, (unsigned)gstats.vram_peak_bytes,
            (unsigned)gstats.vram_main_ram_draws, (unsigned)gstats.vram_oversized,
            (unsigned)gstats.vram_avoided_searches);
        if (gstats.env_group_tests || s_prop_render_flags || gstats.pvs_rejects || gstats.simp_batch_draws)
        {
            platform_log("SceneRender frame=%u scene=%s groups=%u jsp_rejects=%u early_prop_lods=%u jsp_inside=%u subpixel_props=%u pickup_culls=%u anim_skips=%u pvs_rejects=%u simp_batches=%u",
                s_game_frames, s_scene_tag, (unsigned)gstats.env_group_tests,
                (unsigned)gstats.env_group_culled_atomics, (unsigned)gstats.early_prop_lods,
                (unsigned)gstats.env_group_inside_atomics, (unsigned)gstats.subpixel_props,
                (unsigned)gstats.pickup_culls, (unsigned)gstats.anim_eval_skips,
                (unsigned)gstats.pvs_rejects, (unsigned)gstats.simp_batch_draws);
        }
        if (gstats.room_zone > 0 || gstats.room_sphere_rejects > 0)
        {
            platform_log("RoomCull frame=%u scene=%s zone=%d sphere_rejects=%u",
                s_game_frames, s_scene_tag, gstats.room_zone - 1, gstats.room_sphere_rejects);
        }
        if (gstats.kitchen_portals_active)
        {
            const xMat4x3& camera = globals.camera.mat;
            platform_log("KitchenPortals frame=%u atomics=%u meshes=%u eye=(%.3f,%.3f,%.3f) at=(%.3f,%.3f,%.3f)",
                s_game_frames, (unsigned)gstats.kitchen_portal_atomics, (unsigned)gstats.kitchen_portal_meshes,
                (double)camera.pos.x, (double)camera.pos.y, (double)camera.pos.z,
                (double)camera.at.x, (double)camera.at.y, (double)camera.at.z);
        }
        if (gstats.occluder_active > 0 || gstats.occluder_sphere_rejects > 0 || gstats.occluder_aabb_rejects > 0)
        {
            platform_log("OccluderCull frame=%u scene=%s active=%u sphere_rejects=%u aabb_rejects=%u",
                s_game_frames, s_scene_tag, gstats.occluder_active, gstats.occluder_sphere_rejects, gstats.occluder_aabb_rejects);
        }
    }

    if (gstats.skin_profile.sampled)
    {
        platform_log("TextureProfile frame=%u scene=%s binds=%u bind_us=%u upload_bytes=%u mip_binds=%u alpha_draws=%u",
            s_game_frames, s_scene_tag, (unsigned)gstats.texture_binds, (unsigned)gstats.texture_bind_us,
            (unsigned)gstats.texture_upload_bytes, (unsigned)gstats.mip_binds, (unsigned)gstats.alpha_bucket_draws);
        platform_log("StaticProfile frame=%u total=%u submit=%u clip=%u calls=%u", s_game_frames,
            gstats.static_total_us, gstats.static_submit_us, gstats.static_clip_us, gstats.static_submit_calls);
        platform_log("StaticMeshProfile frame=%u tests=%u rejected=%u inside=%u", s_game_frames,
            gstats.mesh_tests, gstats.mesh_rejects, gstats.mesh_inside);
        const PspSkinProfileStats& p = gstats.skin_profile;
        platform_log("SkinSubmit frame=%u refs=%u vertices=%u weight_slots=%u payload=%u uploads=%u reused=%u bones_built=%u bones_reused=%u",
            s_game_frames, gstats.skin_batch_refs, gstats.skin_batch_vertices,
            gstats.skin_batch_weights, gstats.skin_batch_bytes,
            gstats.skin_bone_uploads, gstats.skin_bone_reuses,
            gstats.skin_bones_built, gstats.skin_bones_reused);
        platform_log("RenderProfile frame=%u scene=%s alpha=%u alpha_fx_other=%u calls=%u setup=%u bones=%u tint=%u vertices=%u submit=%u "
                     "ge=%u/%u cpu=%u/%u reuse=%u/%u total=%u wait=%u worst=%u verts=%u path=%u flags=%u",
                     s_game_frames, s_scene_tag, (unsigned)s_sub_us[17],
                     (unsigned)(s_sub_us[14] >= s_sub_us[17] ? s_sub_us[14] - s_sub_us[17] : 0),
                     (unsigned)p.calls,
                     (unsigned)p.stage_us[0], (unsigned)p.stage_us[1], (unsigned)p.stage_us[2],
                     (unsigned)p.stage_us[3], (unsigned)p.stage_us[4],
                     (unsigned)p.path_us[PSP_SKIN_GE], (unsigned)p.path_calls[PSP_SKIN_GE],
                     (unsigned)p.path_us[PSP_SKIN_CPU], (unsigned)p.path_calls[PSP_SKIN_CPU],
                     (unsigned)p.path_us[PSP_SKIN_REUSE], (unsigned)p.path_calls[PSP_SKIN_REUSE],
                     (unsigned)p.total_us, (unsigned)p.wait_us, (unsigned)p.worst_us,
                     (unsigned)p.worst_vertices, (unsigned)p.worst_path, (unsigned)p.worst_flags);
        if (g_psp_detail_prof_active)
        {
            platform_log("DetailPost frame=%u scene=%s scrfx=%u text=%u zclear=%u zui=%u zhud=%u rest=%u cnt(tex=%u mod=%u font=%u hud2d=%u)",
                         s_game_frames, s_scene_tag,
                         (unsigned)s_dp_us[PSP_DP_RP_SCRFX], (unsigned)s_dp_us[PSP_DP_RP_TEXT],
                         (unsigned)s_dp_us[PSP_DP_RP_ZCLEAR], (unsigned)s_dp_us[PSP_DP_RP_ZUI],
                         (unsigned)s_dp_us[PSP_DP_RP_ZHUD], (unsigned)s_dp_us[PSP_DP_RP_REST],
                         (unsigned)s_dp_cnt[PSP_DC_ZUI_TEX], (unsigned)s_dp_cnt[PSP_DC_ZUI_MOD],
                         (unsigned)s_dp_cnt[PSP_DC_ZUI_FONT], (unsigned)s_dp_cnt[PSP_DC_HUD_MOD2D]);
            platform_log("DetailBalBop frame=%u scene=%s bal(fx=%u parsys=%u npc=%u ptank=%u) bop(models=%u lk_sw=%u lk=%u cull=%u mat=%u ren=%u)",
                         s_game_frames, s_scene_tag,
                         (unsigned)s_dp_us[PSP_DP_RB_FX], (unsigned)s_dp_us[PSP_DP_RB_PARSYS],
                         (unsigned)s_dp_us[PSP_DP_RB_NPC], (unsigned)s_dp_us[PSP_DP_RB_PTANK],
                         (unsigned)s_dp_cnt[PSP_DC_BO_MODELS], (unsigned)s_dp_cnt[PSP_DC_BO_LK_SW],
                         (unsigned)s_dp_us[PSP_DP_BO_LK], (unsigned)s_dp_us[PSP_DP_BO_CULL],
                         (unsigned)s_dp_us[PSP_DP_BO_MAT], (unsigned)s_dp_us[PSP_DP_BO_REN]);
            platform_log("DetailUloop frame=%u scene=%s uifont=%u/%u npc=%u/%u pltdyn=%u/%u pktrig=%u/%u par=%u/%u other=%u/%u",
                         s_game_frames, s_scene_tag,
                         (unsigned)s_dp_us[PSP_DP_UL_UIFONT], (unsigned)s_dp_cnt[PSP_DC_UL_UIFONT],
                         (unsigned)s_dp_us[PSP_DP_UL_NPC], (unsigned)s_dp_cnt[PSP_DC_UL_NPC],
                         (unsigned)s_dp_us[PSP_DP_UL_PLTDYN], (unsigned)s_dp_cnt[PSP_DC_UL_PLTDYN],
                         (unsigned)s_dp_us[PSP_DP_UL_PKTRIG], (unsigned)s_dp_cnt[PSP_DC_UL_PKTRIG],
                         (unsigned)s_dp_us[PSP_DP_UL_PAR], (unsigned)s_dp_cnt[PSP_DC_UL_PAR],
                         (unsigned)s_dp_us[PSP_DP_UL_OTHER], (unsigned)s_dp_cnt[PSP_DC_UL_OTHER]);
        }
    }

    if (s_frame_effects_enabled)
    {
        s_frame_effects.indexed_batches = gstats.indexed_sprite_batches;
        s_frame_effects.indexed_quads = gstats.indexed_sprite_quads;
        s_frame_effects.portal_atomics = gstats.kitchen_portal_atomics;
        s_frame_effects.portal_meshes = gstats.kitchen_portal_meshes;
        s_frame_effects.world_us = s_sub_us[9];
        s_frame_effects.opaque_us = s_sub_us[12];
        s_frame_effects.alpha_and_fx_us = s_sub_us[14];
        s_frame_effects.skin_us = gstats.skin_us;
        s_frame_effects.shadows_us = s_sub_us[13];
        s_frame_effects.post_us = s_sub_us[15];
        const PspShadowSurfaceFrame shadows = psp_shadow_surface_frame_stats();
        s_frame_effects.shadow_gather_us = shadows.gather_us;
        s_frame_effects.shadow_clip_us = shadows.clip_us;
        s_frame_effects.shadow_bounds_rejects = shadows.bounds_rejects;
        platform_frame_log_effects(s_game_frames, interval_us, cpu_us, gstats.gpu_wait_us, mem,
                                   &s_frame_effects);
        memset(&s_frame_effects, 0, sizeof(s_frame_effects));
    }
    else
    {
        platform_frame_log(s_game_frames, interval_us, cpu_us, gstats.gpu_wait_us, mem);
    }
    if (!psp_gu_is_active())
    {
        sceDisplayWaitVblankStart();
    }
    ++s_game_frames;
    {
        const unsigned nf = s_game_frames;
        const bool sample_next = (nf == 1 || nf == 5 || nf == 30 || nf == 120 ||
                                  (nf > 120 && nf % 300 == 0) ||
                                  (s_autoexit_enabled && nf == shot_frame));
        s_prof_this_frame = sample_next || s_frame_effects_enabled || s_render_profile_enabled;
        psp_gu_set_perf_sample(s_prof_this_frame ? 1 : 0);
    }

    if (!platform_running() || psp_port_exit_requested())
    {
        platform_log("MemoryProbe point=before_scene_exit frame=%u scene=%s", s_game_frames, s_scene_tag);
        platform_probe_heap();
        platform_log("zGameLoop exit requested by user at frame=%u", s_game_frames);
        s_should_exit = 1;
        return 1;
    }

    if (s_autoexit_enabled &&
        ((s_autoexit_seconds && now_us - s_autoexit_start_us >= (uint64_t)s_autoexit_seconds * 1000000ULL) ||
         (!s_autoexit_seconds && s_game_frames >= kAutoExitFrames)))
    {
        platform_log("MemoryProbe point=before_autoexit frame=%u scene=%s", s_game_frames, s_scene_tag);
        platform_probe_heap();
        platform_log(
            "Stage 2 autoexit: zGameLoop completed %u frames cleanly on %s "
            "(gu_frames=%u draws=%u tris=%u clipped=%u skinned=%u im2d=%u)",
            s_game_frames, s_scene_tag,
            (unsigned)gstats.frames, (unsigned)gstats.draws,
            (unsigned)gstats.submitted_tris, (unsigned)gstats.clipped_tris,
            (unsigned)gstats.skinned_draws, (unsigned)gstats.im2d_draws);
        s_should_exit = 1;
        return 1;
    }
    return 0;
}

extern "C" void psp_port_on_boot_hip_missing(void)
{
    ++s_boot_hook_calls;
    platform_log("zMain reached boot.HIP load (Stage 1 milestone OK); entering Stage 1 interactive loop");

    ensure_debug_screen();
    pspDebugScreenClear();

    unsigned frame = 0;
    const unsigned kAutoExitFrames = 60;
    uint64_t prev_us = platform_time_us();

    while (platform_running() && !psp_port_exit_requested())
    {
        uint64_t now_us = platform_time_us();
        uint64_t interval_us = now_us - prev_us;
        prev_us = now_us;

        U32 pad_bits = 0;
        if (globals.pad0)
        {
            xPadUpdate(globals.currentActivePad, 1.0f / 60.0f);
            pad_bits = globals.pad0->on;
        }
        else
        {
            BfbbInput inp;
            platform_input(&inp);
            pad_bits = inp.buttons;
            if (inp.exit_requested) break;
        }

        if (psp_port_exit_requested() || (pad_bits & XPAD_BUTTON_START))
        {
            platform_log("exit requested by user at frame=%u", frame);
            break;
        }

        BfbbMemory mem = platform_memory();
        pspDebugScreenSetXY(0, 0);
        pspDebugScreenPrintf("BFBB PSP Native C++ Port - Stage 1\n");
        pspDebugScreenPrintf("========================================\n");
        pspDebugScreenPrintf("Engine TUs linked : 198 / 198 (100%%)\n");
        pspDebugScreenPrintf("zMain init status : PASSED up to boot.HIP\n");
        pspDebugScreenPrintf("boot.HIP on disk  : missing (Stage 2)\n");
        pspDebugScreenPrintf("Clocks (actual)   : CPU %d MHz / BUS %d MHz\n",
                             scePowerGetCpuClockFrequencyInt(),
                             scePowerGetBusClockFrequencyInt());
        pspDebugScreenPrintf("iTimeGet()        : %.2f s | frame %u\n",
                             (double)iTimeDiffSec(0, iTimeGet()), frame);
        pspDebugScreenPrintf("Pad bits / stick  : 0x%08X | (%d, %d)\n",
                             (unsigned)pad_bits,
                             globals.pad0 ? (int)globals.pad0->analog1.x : 0,
                             globals.pad0 ? (int)globals.pad0->analog1.y : 0);
        pspDebugScreenPrintf("Kernel RAM free   : %lu KiB (largest %lu KiB)\n",
                             (unsigned long)(mem.kernel_free / 1024U),
                             (unsigned long)(mem.kernel_largest / 1024U));
        pspDebugScreenPrintf("Tracked allocs    : live %lu KiB / peak %lu KiB\n",
                             (unsigned long)(mem.tracked_live / 1024U),
                             (unsigned long)(mem.tracked_peak / 1024U));
        pspDebugScreenPrintf("\nPress START or HOME to exit cleanly.\n");

        platform_frame_log(frame, interval_us, 0, 0, mem);
        sceDisplayWaitVblankStart();
        ++frame;

        if (s_autoexit_enabled && frame >= kAutoExitFrames)
        {
            platform_log("autoexit.txt active: exiting cleanly after %u frames", frame);
            break;
        }
    }
}

__attribute__((optimize("Os"))) int main(int argc, char** argv)
{
    if (platform_init() < 0)
    {
        platform_log("platform_init failed");
        platform_shutdown();
        sceKernelExitGame();
        return 1;
    }

    // Original GC/PS2 engine code relies on IEEE exception-free FPU semantics
    // (e.g. FLOAT_MAX sentinels, 0/0 normals). Disable hardware FPU traps and
    // enable flush-to-zero (FS=1) on PSP Allegrex FCSR.
    uint32_t fcr_before = 0, fcr_after = 0;
    platform_fpu_thread_init(&fcr_before, &fcr_after);
    platform_log("FPU FCSR: before=0x%08X after=0x%08X", (unsigned)fcr_before, (unsigned)fcr_after);

    s_autoexit_enabled = check_autoexit_marker();
    s_frame_effects_enabled = platform_frame_effects_enabled() != 0;
    const char* const hidden_effect_markers[BFBB_FX_COUNT] = {
        "fx-no-mist.txt", "fx-no-robot-smoke.txt", "fx-no-sparkles.txt"
    };
    for (unsigned i = 0; i < BFBB_FX_COUNT; ++i)
    {
        FILE* marker = fopen(hidden_effect_markers[i], "rb");
        if (marker)
        {
            s_hidden_particle_effects |= 1u << i;
            fclose(marker);
        }
    }
    platform_log("FrameEffects: profile=%d hidden_mask=0x%X", s_frame_effects_enabled,
                 s_hidden_particle_effects);
    FILE* indexed_sprites_off = fopen("indexed-sprites-off.txt", "rb");
    const bool indexed_sprites = indexed_sprites_off == NULL;
    psp_gu_set_indexed_sprites(indexed_sprites);
    if (indexed_sprites_off) fclose(indexed_sprites_off);
    FILE* shadow_bounds_off = fopen("shadow-bounds-off.txt", "rb");
    const bool shadow_bounds = shadow_bounds_off == NULL;
    psp_shadow_surface_configure(s_frame_effects_enabled, shadow_bounds);
    if (shadow_bounds_off) fclose(shadow_bounds_off);
    platform_log("BubbleBounce: one-pass enabled=1");
    FILE* trace = fopen("dialogtrace.txt", "rb");
    s_dialogue_trace = trace != NULL;
    if (trace) fclose(trace);
    FILE* render_profile = fopen("renderprofile.txt", "rb");
    s_render_profile_enabled = render_profile != NULL;
    g_psp_detail_prof_active = s_render_profile_enabled ? 1 : 0;
    psp_gu_set_render_profile(s_render_profile_enabled);
    FILE* scratch_off = fopen("scratchpad-off.txt", "rb");
    psp_scratchpad_configure(scratch_off == NULL ? 1 : 0);
    if (scratch_off) fclose(scratch_off);
    platform_log("Scratchpad: mode=%s addr=0x%08lX used=%u/%uB",
                 psp_scratchpad_mode(), (unsigned long)(uintptr_t)g_psp_scratchpad_ptr,
                 (unsigned)sizeof(PspScratchpadRam), (unsigned)PSP_SCRATCHPAD_BYTES);
    FILE* vfpu_off = fopen("vfpu-off.txt", "rb");
    psp_vfpu_configure(vfpu_off == NULL ? 1 : 0);
    if (vfpu_off) fclose(vfpu_off);
    float vfpu_err = 0.0f;
    const int vfpu_ok = psp_vfpu_self_test(&vfpu_err);
    platform_log("VFPU: enabled=%d selftest=%s max_err=%.6g",
                 g_psp_vfpu_enabled, vfpu_ok ? "OK" : "FAIL", (double)vfpu_err);
    if (render_profile)
    {
        FILE* vram_bypass = fopen("profile-vram-bypass.txt", "rb");
        FILE* hide_alpha_bucket = fopen("profile-hide-alpha-bucket.txt", "rb");
        psp_gu_profile_vram_bypass(vram_bypass != NULL);
        s_profile_hide_alpha_bucket = hide_alpha_bucket != NULL;
        platform_log("RenderProfile: vram_bypass=%d hide_alpha_bucket=%d",
                     vram_bypass != NULL, s_profile_hide_alpha_bucket);
        if (vram_bypass) fclose(vram_bypass);
        if (hide_alpha_bucket) fclose(hide_alpha_bucket);
        fclose(render_profile);
        render_profile = NULL;
    }
#ifdef BFBB_SCENE_OPTIMIZATIONS_DEFAULT_ON
    FILE* env_groups = fopen("env-groups-off.txt", "rb");
    FILE* early_prop_lod = fopen("early-prop-lod-off.txt", "rb");
    const bool env_groups_enabled = env_groups == NULL;
    const bool early_lod_enabled = early_prop_lod == NULL;
    FILE* subpixel_props = fopen("subpixel-props-off.txt", "rb");
    const bool subpixel_enabled = subpixel_props == NULL;
#else
    FILE* env_groups = fopen("env-groups.txt", "rb");
    FILE* early_prop_lod = fopen("early-prop-lod.txt", "rb");
    const bool env_groups_enabled = env_groups != NULL;
    const bool early_lod_enabled = early_prop_lod != NULL;
    FILE* subpixel_props = fopen("subpixel-props.txt", "rb");
    const bool subpixel_enabled = subpixel_props != NULL;
#endif
    FILE* vram_retry_off = fopen("vram-retry-cache-off.txt", "rb");
    psp_env_set_group_cull(env_groups_enabled);
    s_prop_render_flags = (early_lod_enabled ? PSP_PROP_EARLY_LOD : 0) |
                          (subpixel_enabled ? PSP_PROP_CULL_SUBPIXEL : 0);
    psp_gu_set_vram_retry_cache(vram_retry_off == NULL);
    platform_log("SceneRender: env_groups=%d early_prop_lod=%d vram_retry_cache=%d subpixel_props=%d",
                 env_groups_enabled, early_lod_enabled, vram_retry_off == NULL, subpixel_enabled);
    if (env_groups) fclose(env_groups);
    if (early_prop_lod) fclose(early_prop_lod);
    if (subpixel_props) fclose(subpixel_props);
    if (vram_retry_off) fclose(vram_retry_off);
    FILE* skin_submit_off = fopen("skinsubmit-off.txt", "rb");
    FILE* skin_w32 = fopen("skin-w32.txt", "rb");
    psp_gu_set_skin_submit(skin_submit_off == NULL);
    psp_gu_set_skin_w8(skin_w32 == NULL);
    platform_log("SkinSubmit: optimized=%d w8=%d", skin_submit_off ? 0 : 1, skin_w32 ? 0 : 1);
    if (skin_submit_off) fclose(skin_submit_off);
    if (skin_w32) fclose(skin_w32);
    FILE* distance_file = fopen("drawdistance.txt", "rb");
    float draw_distance_min = 0.0f, draw_distance_max = 0.0f;
    if (distance_file)
    {
        char text[48] = {};
        size_t size = fread(text, 1, sizeof(text) - 1, distance_file);
        if (size < sizeof(text) - 1 && !ferror(distance_file))
            psp_parse_draw_distance_range(text, draw_distance_min, draw_distance_max);
        fclose(distance_file);
    }
    psp_gu_set_draw_distance_range(draw_distance_min, draw_distance_max);
    psp_loc_init();
    psp_quick_menu_init(draw_distance_min, draw_distance_max);
    if (draw_distance_max > draw_distance_min + 0.01f)
        platform_log("DrawDistance: configured=%.1f..%.1f (adaptive adventure worlds)",
                     (double)draw_distance_min, (double)draw_distance_max);
    else
        platform_log("DrawDistance: configured=%.1f (adventure worlds; 0=original)", (double)draw_distance_max);
    FILE* mipmap_file = fopen("mipmap-mode.txt", "rb");
    PspMipmapMode mipmap_mode = PSP_MIP_TRILINEAR;
    if (mipmap_file)
    {
        char text[32] = {};
        size_t size = fread(text, 1, sizeof(text) - 1, mipmap_file);
        if (!ferror(mipmap_file))
        {
            text[size] = '\0';
            mipmap_mode = psp_parse_mipmap_mode(text);
        }
        fclose(mipmap_file);
    }
    psp_gu_set_mipmap_mode((int)mipmap_mode);
    platform_log("MipmapMode: mode=%s", psp_mipmap_mode_name((int)mipmap_mode));
    FILE* vram_mips_off = fopen("vram-mips-off.txt", "rb");
    psp_gu_set_vram_mips_enabled(vram_mips_off == NULL ? 1 : 0);
    platform_log("VramMips: enabled=%d", vram_mips_off ? 0 : 1);
    if (vram_mips_off) fclose(vram_mips_off);
    FILE* async_present_off = fopen("async-present-off.txt", "rb");
    psp_gu_set_async_present(async_present_off == NULL ? 1 : 0);
    platform_log("AsyncPresent: enabled=%d", async_present_off ? 0 : 1);
    if (async_present_off) fclose(async_present_off);
    FILE* triple_buf_off = fopen("triple-buffer-off.txt", "rb");
    psp_gu_set_triple_buffer(triple_buf_off == NULL ? 1 : 0);
    platform_log("TripleBuffer: configured=%d", triple_buf_off ? 0 : 1);
    if (triple_buf_off) fclose(triple_buf_off);
    PspEdramConfig edram_cfg;
    psp_edram_default_config(&edram_cfg);
    FILE* edram_file = fopen("edram.txt", "rb");
    if (edram_file)
    {
        char text[128] = {};
        size_t size = fread(text, 1, sizeof(text) - 1, edram_file);
        if (!ferror(edram_file))
        {
            text[size] = '\0';
            psp_edram_parse_config(text, &edram_cfg);
        }
        fclose(edram_file);
    }
    FILE* edram_list_off = fopen("edram-list-off.txt", "rb");
    if (edram_list_off) { edram_cfg.want_list = 0u; fclose(edram_list_off); }
    FILE* edram_clip_off = fopen("edram-clip-off.txt", "rb");
    if (edram_clip_off) { edram_cfg.want_clip = 0u; fclose(edram_clip_off); }
    FILE* edram_im_off = fopen("edram-im-off.txt", "rb");
    if (edram_im_off) { edram_cfg.want_im = 0u; fclose(edram_im_off); }
    FILE* edram_vram_off = fopen("edram-vram-off.txt", "rb");
    if (edram_vram_off) { edram_cfg.want_vram = 0u; fclose(edram_vram_off); }
    FILE* edram_clip_uncached = fopen("edram-clip-uncached.txt", "rb");
    if (edram_clip_uncached) { edram_cfg.clip_uncached = 1u; fclose(edram_clip_uncached); }
    psp_edram_configure(&edram_cfg);
    platform_log("Edram: configured mode=%d want(list=%u clip=%u im=%u vram=%u clip_uncached=%u)",
                 edram_cfg.mode, (unsigned)edram_cfg.want_list, (unsigned)edram_cfg.want_clip,
                 (unsigned)edram_cfg.want_im, (unsigned)edram_cfg.want_vram,
                 (unsigned)edram_cfg.clip_uncached);
    FILE* me_off = fopen("me-off.txt", "rb");
    FILE* me_cpu_job = fopen("me-cpu-job.txt", "rb");
    psp_me_configure(me_off == NULL ? 1 : 0);
    psp_me_configure_cpu_job(me_cpu_job != NULL ? 1 : 0);
    platform_log("MediaEngine: configured=%d cpu_job=%d",
                 me_off ? 0 : 1, me_cpu_job ? 1 : 0);
    if (me_off) fclose(me_off);
    if (me_cpu_job) fclose(me_cpu_job);
    FILE* room_cull_off = fopen("roomcull-off.txt", "rb");
    psp_gu_set_room_cull(room_cull_off == NULL);
    platform_log("RoomCull: enabled=%d", room_cull_off ? 0 : 1);
    if (room_cull_off) fclose(room_cull_off);
    FILE* kitchen_portals_off = fopen("kitchen-portals-off.txt", "rb");
    const bool kitchen_portals = kitchen_portals_off == NULL;
    psp_gu_set_kitchen_portals(kitchen_portals);
    if (kitchen_portals_off) fclose(kitchen_portals_off);
    platform_log("RenderOptimizations: kitchen_portals=%d indexed_sprites=%d shadow_bounds=%d",
                 kitchen_portals, indexed_sprites, shadow_bounds);
    FILE* occ_cull_on = fopen("occludercull-on.txt", "rb");
    FILE* occ_cull_off = fopen("occludercull-off.txt", "rb");
    const bool occ_cull_enabled = (occ_cull_on != NULL) && (occ_cull_off == NULL);
    psp_gu_set_occluder_cull(occ_cull_enabled);
    platform_log("OccluderCull: enabled=%d", occ_cull_enabled ? 1 : 0);
    if (occ_cull_on) fclose(occ_cull_on);
    if (occ_cull_off) fclose(occ_cull_off);
    psp_bubble_bounce_profile(s_render_profile_enabled);
    if (s_render_profile_enabled)
    {
        platform_log("RenderProfile enabled: sampled every 30 GU frames; diagnostic timing, not FPS acceptance");
    }
    s_should_exit = 0;
    s_scene_load_count = 0;
    s_game_frames = 0;
    psp_rw_reset_loader_stats();
    platform_log("BFBB PSP Port start (autoexit=%d bfbb_main=%p)", s_autoexit_enabled ? 1 : 0, (void*)bfbb_main);

    bfbb_main(argc, argv);
    psp_quick_menu_flush_saves(1);
    psp_bubble_bounce_report();

    platform_log("bfbb_main returned cleanly (boot_hook_calls=%u scenes_loaded=%u game_frames=%u)",
                 s_boot_hook_calls, s_scene_load_count, s_game_frames);
    platform_log("ExitStep: platform_shutdown");
    platform_shutdown();
    sceKernelExitGame();
    return 0;
}
