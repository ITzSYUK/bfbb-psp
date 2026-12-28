#pragma once

#include <ctype.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "psp_draw_distance.h"

// PSP controller bit masks (match <pspctrl.h> so host tests need no PSPSDK headers).
enum
{
    PSP_QM_BTN_SELECT   = 0x000001u,
    PSP_QM_BTN_START    = 0x000008u,
    PSP_QM_BTN_UP       = 0x000010u,
    PSP_QM_BTN_RIGHT    = 0x000020u,
    PSP_QM_BTN_DOWN     = 0x000040u,
    PSP_QM_BTN_LEFT     = 0x000080u,
    PSP_QM_BTN_LTRIGGER = 0x000100u,
    PSP_QM_BTN_RTRIGGER = 0x000200u,
    PSP_QM_BTN_TRIANGLE = 0x001000u,
    PSP_QM_BTN_CIRCLE   = 0x002000u,
    PSP_QM_BTN_CROSS    = 0x004000u,
    PSP_QM_BTN_SQUARE   = 0x008000u,
    PSP_QM_COMBO_MASK   = PSP_QM_BTN_LTRIGGER | PSP_QM_BTN_RTRIGGER | PSP_QM_BTN_SELECT
};

enum PspOverlayMode
{
    PSP_OVERLAY_OFF      = 0,
    PSP_OVERLAY_COMPACT  = 1,
    PSP_OVERLAY_DETAILED = 2,
    PSP_OVERLAY_COUNT    = 3
};

enum PspOverlayCorner
{
    PSP_CORNER_TOP_LEFT  = 0,
    PSP_CORNER_TOP_RIGHT = 1,
    PSP_CORNER_BOT_LEFT  = 2,
    PSP_CORNER_BOT_RIGHT = 3,
    PSP_CORNER_COUNT     = 4
};

enum PspDrawPresetId
{
    PSP_PRESET_LOW_60        = 0,
    PSP_PRESET_MED_90        = 1,
    PSP_PRESET_HIGH_120      = 2,
    PSP_PRESET_HIGHP_150     = 3,
    PSP_PRESET_ULTRA_190     = 4,
    PSP_PRESET_ULTRAP_230    = 5,
    PSP_PRESET_ORIGINAL      = 6,
    PSP_PRESET_BUILTIN_COUNT = 7,
    PSP_PRESET_CUSTOM        = 7
};

enum PspRocketButton
{
    PSP_ROCKET_BTN_DDOWN  = 0,
    PSP_ROCKET_BTN_DUP    = 1,
    PSP_ROCKET_BTN_SELECT = 2,
    PSP_ROCKET_BTN_L      = 3,
    PSP_ROCKET_BTN_COUNT  = 4
};

enum PspQuickMenuItem
{
    PSP_QM_ITEM_OVERLAY    = 0,
    PSP_QM_ITEM_CORNER     = 1,
    PSP_QM_ITEM_FPS_CAP    = 2,
    PSP_QM_ITEM_PRESET     = 3,
    PSP_QM_ITEM_ADAPTIVE   = 4,
    PSP_QM_ITEM_DISTANCE   = 5,
    PSP_QM_ITEM_ROCKET_BTN = 6,
    PSP_QM_ITEM_ROCKET_Y   = 7,
    PSP_QM_ITEM_STICK      = 8,
    PSP_QM_ITEM_LANGUAGE   = 9,
    PSP_QM_ITEM_RESET      = 10,
    PSP_QM_ITEM_COUNT      = 11
};

struct PspDrawPresetDef
{
    const char* label;
    float dist;
};

inline const PspDrawPresetDef* psp_qm_presets()
{
    static const PspDrawPresetDef kPresets[PSP_PRESET_BUILTIN_COUNT] = {
        { "LOW (60m)",      60.0f },
        { "MEDIUM (90m)",   90.0f },
        { "HIGH (120m)",   120.0f },
        { "HIGH+ (150m)",  150.0f },
        { "ULTRA (190m)",  190.0f },
        { "ULTRA+ (230m)", 230.0f },
        { "ORIGINAL",        0.0f }
    };
    return kPresets;
}

inline float psp_qm_adaptive_min_for(float max_dist)
{
    if (max_dist < PSP_DRAW_DISTANCE_MIN) return 0.0f;
    int drop = ((int)(max_dist * 0.20f + 2.5f) / 5) * 5;
    if (drop < 20) drop = 20;
    float dmin = max_dist - (float)drop;
    if (dmin < PSP_DRAW_DISTANCE_MIN) dmin = PSP_DRAW_DISTANCE_MIN;
    return dmin;
}

inline int psp_qm_match_preset(float dmin, float dmax)
{
    if (dmin < PSP_DRAW_DISTANCE_MIN || dmax < PSP_DRAW_DISTANCE_MIN) return PSP_PRESET_ORIGINAL;
    const PspDrawPresetDef* defs = psp_qm_presets();
    for (int i = 0; i < PSP_PRESET_BUILTIN_COUNT; ++i)
    {
        if (defs[i].dist >= PSP_DRAW_DISTANCE_MIN && fabsf(defs[i].dist - dmax) < 0.25f)
        {
            return i;
        }
    }
    return PSP_PRESET_CUSTOM;
}

inline const char* psp_qm_preset_name(int preset_id)
{
    if (preset_id >= 0 && preset_id < PSP_PRESET_BUILTIN_COUNT)
        return psp_qm_presets()[preset_id].label;
    return "CUSTOM";
}

inline const char* psp_qm_overlay_name(int mode)
{
    switch (mode)
    {
    case PSP_OVERLAY_COMPACT:  return "COMPACT";
    case PSP_OVERLAY_DETAILED: return "DETAILED";
    default:                   return "OFF";
    }
}

inline const char* psp_qm_corner_name(int corner)
{
    switch (corner)
    {
    case PSP_CORNER_TOP_RIGHT: return "TOP-RIGHT";
    case PSP_CORNER_BOT_LEFT:  return "BOT-LEFT";
    case PSP_CORNER_BOT_RIGHT: return "BOT-RIGHT";
    default:                   return "TOP-LEFT";
    }
}

inline const char* psp_qm_overlay_cfg_token(int mode)
{
    switch (mode)
    {
    case PSP_OVERLAY_COMPACT:  return "compact";
    case PSP_OVERLAY_DETAILED: return "detailed";
    default:                   return "off";
    }
}

inline const char* psp_qm_corner_cfg_token(int corner)
{
    switch (corner)
    {
    case PSP_CORNER_TOP_RIGHT: return "top-right";
    case PSP_CORNER_BOT_LEFT:  return "bot-left";
    case PSP_CORNER_BOT_RIGHT: return "bot-right";
    default:                   return "top-left";
    }
}

inline const char* psp_qm_lang_name(bool ru, bool available)
{
    if (!available) return "EN (NO PACK)";
    return ru ? "RUSSIAN" : "ENGLISH";
}

inline const char* psp_qm_lang_cfg_token(bool ru)
{
    return ru ? "ru" : "en";
}

inline bool psp_qm_ieq(const char* a, const char* b)
{
    if (!a || !b) return false;
    while (*a && *b)
    {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return false;
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}

inline int psp_qm_parse_overlay_token(const char* val, int fallback)
{
    if (!val) return fallback;
    if (psp_qm_ieq(val, "0") || psp_qm_ieq(val, "off")) return PSP_OVERLAY_OFF;
    if (psp_qm_ieq(val, "1") || psp_qm_ieq(val, "compact") || psp_qm_ieq(val, "on")) return PSP_OVERLAY_COMPACT;
    if (psp_qm_ieq(val, "2") || psp_qm_ieq(val, "detailed") || psp_qm_ieq(val, "full")) return PSP_OVERLAY_DETAILED;
    return fallback;
}

inline const char* psp_qm_rocket_btn_name(int btn)
{
    switch (btn)
    {
    case PSP_ROCKET_BTN_DUP:    return "D-PAD UP";
    case PSP_ROCKET_BTN_SELECT: return "SELECT";
    case PSP_ROCKET_BTN_L:      return "L (ORIG)";
    default:                    return "D-PAD DOWN";
    }
}

inline const char* psp_qm_rocket_btn_cfg_token(int btn)
{
    switch (btn)
    {
    case PSP_ROCKET_BTN_DUP:    return "d-up";
    case PSP_ROCKET_BTN_SELECT: return "select";
    case PSP_ROCKET_BTN_L:      return "l";
    default:                    return "d-down";
    }
}

inline const char* psp_qm_rocket_y_name(bool invert)
{
    return invert ? "INVERTED" : "NORMAL";
}

inline const char* psp_qm_rocket_y_cfg_token(bool invert)
{
    return invert ? "inverted" : "normal";
}

inline const char* psp_qm_stick_name(bool soft)
{
    return soft ? "SOFT (SNEAK)" : "LINEAR";
}

inline const char* psp_qm_stick_cfg_token(bool soft)
{
    return soft ? "soft" : "linear";
}

inline bool psp_qm_parse_stick_token(const char* val, bool fallback)
{
    if (!val) return fallback;
    if (psp_qm_ieq(val, "soft") || psp_qm_ieq(val, "sneak") || psp_qm_ieq(val, "1") || psp_qm_ieq(val, "on"))
        return true;
    if (psp_qm_ieq(val, "linear") || psp_qm_ieq(val, "orig") || psp_qm_ieq(val, "0") || psp_qm_ieq(val, "off"))
        return false;
    return fallback;
}

inline const char* psp_qm_fps_cap_name(int fps_cap)
{
    return (fps_cap <= 30) ? "30 FPS" : "60 FPS";
}

inline int psp_qm_parse_fps_cap_token(const char* val, int fallback)
{
    if (!val) return fallback;
    if (psp_qm_ieq(val, "30") || psp_qm_ieq(val, "30fps")) return 30;
    if (psp_qm_ieq(val, "60") || psp_qm_ieq(val, "60fps") || psp_qm_ieq(val, "off") || psp_qm_ieq(val, "0"))
        return 60;
    return fallback;
}

inline const char* psp_qm_adaptive_name(bool enabled)
{
    return enabled ? "ON" : "OFF";
}

inline const char* psp_qm_adaptive_cfg_token(bool enabled)
{
    return enabled ? "on" : "off";
}

inline bool psp_qm_parse_adaptive_token(const char* val, bool fallback)
{
    if (!val) return fallback;
    if (psp_qm_ieq(val, "1") || psp_qm_ieq(val, "on") || psp_qm_ieq(val, "true") || psp_qm_ieq(val, "yes"))
        return true;
    if (psp_qm_ieq(val, "0") || psp_qm_ieq(val, "off") || psp_qm_ieq(val, "false") || psp_qm_ieq(val, "no"))
        return false;
    return fallback;
}

inline int psp_qm_parse_corner_token(const char* val, int fallback)
{
    if (!val) return fallback;
    if (psp_qm_ieq(val, "0") || psp_qm_ieq(val, "top-left") || psp_qm_ieq(val, "tl")) return PSP_CORNER_TOP_LEFT;
    if (psp_qm_ieq(val, "1") || psp_qm_ieq(val, "top-right") || psp_qm_ieq(val, "tr")) return PSP_CORNER_TOP_RIGHT;
    if (psp_qm_ieq(val, "2") || psp_qm_ieq(val, "bot-left") || psp_qm_ieq(val, "bl")) return PSP_CORNER_BOT_LEFT;
    if (psp_qm_ieq(val, "3") || psp_qm_ieq(val, "bot-right") || psp_qm_ieq(val, "br")) return PSP_CORNER_BOT_RIGHT;
    return fallback;
}

inline int psp_qm_parse_rocket_btn_token(const char* val, int fallback)
{
    if (!val) return fallback;
    if (psp_qm_ieq(val, "0") || psp_qm_ieq(val, "d-down") || psp_qm_ieq(val, "ddown") || psp_qm_ieq(val, "down"))
        return PSP_ROCKET_BTN_DDOWN;
    if (psp_qm_ieq(val, "1") || psp_qm_ieq(val, "d-up") || psp_qm_ieq(val, "dup") || psp_qm_ieq(val, "up"))
        return PSP_ROCKET_BTN_DUP;
    if (psp_qm_ieq(val, "2") || psp_qm_ieq(val, "select") || psp_qm_ieq(val, "sel"))
        return PSP_ROCKET_BTN_SELECT;
    if (psp_qm_ieq(val, "3") || psp_qm_ieq(val, "l") || psp_qm_ieq(val, "l1") || psp_qm_ieq(val, "orig"))
        return PSP_ROCKET_BTN_L;
    return fallback;
}

inline bool psp_qm_parse_rocket_y_token(const char* val, bool fallback)
{
    if (!val) return fallback;
    if (psp_qm_ieq(val, "0") || psp_qm_ieq(val, "normal") || psp_qm_ieq(val, "off") || psp_qm_ieq(val, "no"))
        return false;
    if (psp_qm_ieq(val, "1") || psp_qm_ieq(val, "inverted") || psp_qm_ieq(val, "invert") || psp_qm_ieq(val, "on"))
        return true;
    return fallback;
}

struct PspFrameMetrics
{
    uint64_t last_present_us;
    uint64_t last_display_us;
    uint64_t last_cpu_sample_us;
    float ema_interval_us;
    float ema_cpu_us;
    float disp_fps;
    float disp_frame_ms;
    float disp_cpu_ms;
    float disp_draw_dist;
    bool disp_draw_active;
    bool has_interval;
    bool has_cpu;

    void reset()
    {
        memset(this, 0, sizeof(*this));
        ema_interval_us = 33333.0f;
        disp_fps = 30.0f;
        disp_frame_ms = 33.3f;
    }

    void note_cpu_sample(uint64_t now_us, uint32_t cpu_us)
    {
        if (cpu_us == 0u || cpu_us > 500000u) return;
        if (!has_cpu)
        {
            ema_cpu_us = (float)cpu_us;
            has_cpu = true;
        }
        else
        {
            ema_cpu_us = ema_cpu_us * 0.85f + (float)cpu_us * 0.15f;
        }
        last_cpu_sample_us = now_us;
    }

    void on_present(uint64_t now_us, uint32_t fallback_non_idle_us,
                    float live_draw_dist, bool live_draw_active)
    {
        if (last_present_us > 0u && now_us > last_present_us)
        {
            const uint64_t dt = now_us - last_present_us;
            // Ignore loading/suspend pauses > 500 ms so the displayed FPS recovers cleanly.
            if (dt >= 2000u && dt <= 500000u)
            {
                if (!has_interval)
                {
                    ema_interval_us = (float)dt;
                    has_interval = true;
                }
                else
                {
                    ema_interval_us = ema_interval_us * 0.85f + (float)dt * 0.15f;
                }
            }
        }
        last_present_us = now_us;

        // If outside zGameLoop (e.g. front-end menu), keep CPU readout roughly populated.
        if (fallback_non_idle_us > 0u && fallback_non_idle_us <= 500000u &&
            (!has_cpu || now_us > last_cpu_sample_us + 500000ULL))
        {
            note_cpu_sample(now_us, fallback_non_idle_us);
        }

        disp_draw_dist = live_draw_dist;
        disp_draw_active = live_draw_active;

        if (last_display_us == 0u || now_us >= last_display_us + 150000ULL)
        {
            last_display_us = now_us;
            if (has_interval && ema_interval_us > 1000.0f)
            {
                float fps = 1000000.0f / ema_interval_us;
                if (fps > 99.9f) fps = 99.9f;
                if (fps < 0.0f) fps = 0.0f;
                disp_fps = fps;
                disp_frame_ms = ema_interval_us * 0.001f;
            }
            if (has_cpu)
            {
                disp_cpu_ms = ema_cpu_us * 0.001f;
            }
        }
    }
};

struct PspQuickMenuState
{
    int overlay_mode;
    int overlay_corner;
    int fps_cap;
    float draw_min;
    float draw_max;
    int preset_id;
    bool adaptive_enabled;
    int rocket_btn;
    bool rocket_y_invert;
    bool stick_soft;
    bool language_ru;
    bool language_explicit;
    bool language_available;

    bool open;
    int selected;
    bool combo_latched;
    uint32_t prev_buttons;
    uint32_t swallow_buttons;
    uint32_t repeat_dir;
    uint64_t repeat_next_us;
    uint64_t opened_at_us;
    uint64_t anim_us;

    bool dirty_cfg;
    bool dirty_draw;
    uint8_t save_fail_count;
    uint64_t dirty_since_us;
    uint64_t saved_banner_until_us;

    char scene_tag[8];
    bool scene_eligible;
    PspFrameMetrics metrics;

    void init(float init_dmin, float init_dmax)
    {
        memset(this, 0, sizeof(*this));
        overlay_mode = PSP_OVERLAY_OFF;
        overlay_corner = PSP_CORNER_TOP_LEFT;
        fps_cap = 60;
        rocket_btn = PSP_ROCKET_BTN_DDOWN;
        rocket_y_invert = false;
        stick_soft = true;
        set_draw_range_internal(init_dmin, init_dmax);
        adaptive_enabled = is_adaptive();
        strcpy(scene_tag, "NONE");
        scene_eligible = false;
        metrics.reset();
    }

    void set_draw_range_internal(float dmin, float dmax)
    {
        if (dmin >= PSP_DRAW_DISTANCE_MIN && dmax >= dmin && dmax <= PSP_DRAW_DISTANCE_MAX)
        {
            draw_min = dmin;
            draw_max = dmax;
        }
        else
        {
            draw_min = 0.0f;
            draw_max = 0.0f;
        }
        preset_id = psp_qm_match_preset(draw_min, draw_max);
    }

    bool is_original() const
    {
        return draw_min < PSP_DRAW_DISTANCE_MIN || draw_max < PSP_DRAW_DISTANCE_MIN;
    }

    bool is_adaptive() const
    {
        return !is_original() && draw_max > draw_min + 0.01f;
    }

    bool wants_render() const
    {
        return open || overlay_mode != PSP_OVERLAY_OFF;
    }

    void set_scene(const char* tag, bool eligible)
    {
        if (tag && tag[0])
        {
            size_t i = 0;
            for (; i < 7u && tag[i]; ++i) scene_tag[i] = tag[i];
            scene_tag[i] = '\0';
        }
        else
        {
            strcpy(scene_tag, "NONE");
        }
        scene_eligible = eligible;
    }

    void parse_cfg(const char* text)
    {
        if (!text) return;
        const char* p = text;
        while (*p)
        {
            while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p;
            if (!*p) break;
            if (*p == '#' || *p == ';')
            {
                while (*p && *p != '\n') ++p;
                continue;
            }
            char key[32];
            char val[32];
            size_t ki = 0;
            while (*p && *p != '=' && *p != '\r' && *p != '\n')
            {
                if (!isspace((unsigned char)*p) && ki + 1 < sizeof(key)) key[ki++] = *p;
                ++p;
            }
            key[ki] = '\0';
            if (*p == '=')
            {
                ++p;
                size_t vi = 0;
                while (*p && *p != '\r' && *p != '\n')
                {
                    if (!isspace((unsigned char)*p) && vi + 1 < sizeof(val)) val[vi++] = *p;
                    ++p;
                }
                val[vi] = '\0';
                if (psp_qm_ieq(key, "overlay"))
                    overlay_mode = psp_qm_parse_overlay_token(val, overlay_mode);
                else if (psp_qm_ieq(key, "corner"))
                    overlay_corner = psp_qm_parse_corner_token(val, overlay_corner);
                else if (psp_qm_ieq(key, "fps_cap"))
                    fps_cap = psp_qm_parse_fps_cap_token(val, fps_cap);
                else if (psp_qm_ieq(key, "adaptive"))
                {
                    if (is_original())
                        adaptive_enabled = psp_qm_parse_adaptive_token(val, adaptive_enabled);
                }
                else if (psp_qm_ieq(key, "rocket_btn"))
                    rocket_btn = psp_qm_parse_rocket_btn_token(val, rocket_btn);
                else if (psp_qm_ieq(key, "rocket_y"))
                    rocket_y_invert = psp_qm_parse_rocket_y_token(val, rocket_y_invert);
                else if (psp_qm_ieq(key, "stick"))
                    stick_soft = psp_qm_parse_stick_token(val, stick_soft);
                else if (psp_qm_ieq(key, "language") || psp_qm_ieq(key, "lang"))
                {
                    if (psp_qm_ieq(val, "ru") || psp_qm_ieq(val, "russian"))
                    {
                        language_ru = true;
                        language_explicit = true;
                    }
                    else if (psp_qm_ieq(val, "en") || psp_qm_ieq(val, "english"))
                    {
                        language_ru = false;
                        language_explicit = true;
                    }
                }
            }
            else
            {
                while (*p && *p != '\n') ++p;
            }
        }
    }

    void format_cfg(char* out, size_t cap) const
    {
        if (!out || cap == 0u) return;
        if (language_explicit || language_available)
        {
            snprintf(out, cap,
                     "overlay=%s\ncorner=%s\nfps_cap=%d\nadaptive=%s\nrocket_btn=%s\nrocket_y=%s\nstick=%s\nlanguage=%s\n",
                     psp_qm_overlay_cfg_token(overlay_mode),
                     psp_qm_corner_cfg_token(overlay_corner),
                     fps_cap,
                     psp_qm_adaptive_cfg_token(adaptive_enabled),
                     psp_qm_rocket_btn_cfg_token(rocket_btn),
                     psp_qm_rocket_y_cfg_token(rocket_y_invert),
                     psp_qm_stick_cfg_token(stick_soft),
                     psp_qm_lang_cfg_token(language_ru));
        }
        else
        {
            snprintf(out, cap,
                     "overlay=%s\ncorner=%s\nfps_cap=%d\nadaptive=%s\nrocket_btn=%s\nrocket_y=%s\nstick=%s\n",
                     psp_qm_overlay_cfg_token(overlay_mode),
                     psp_qm_corner_cfg_token(overlay_corner),
                     fps_cap,
                     psp_qm_adaptive_cfg_token(adaptive_enabled),
                     psp_qm_rocket_btn_cfg_token(rocket_btn),
                     psp_qm_rocket_y_cfg_token(rocket_y_invert),
                     psp_qm_stick_cfg_token(stick_soft));
        }
    }

    void format_draw_distance_file(char* out, size_t cap) const
    {
        if (!out || cap == 0u) return;
        if (is_original())
        {
            snprintf(out, cap, "original\n");
        }
        else if (is_adaptive())
        {
            snprintf(out, cap, "%d-%d\n", (int)(draw_min + 0.5f), (int)(draw_max + 0.5f));
        }
        else
        {
            snprintf(out, cap, "%d\n", (int)(draw_max + 0.5f));
        }
    }

    void format_distance_value(char* out, size_t cap) const
    {
        if (!out || cap == 0u) return;
        if (is_original())
        {
            snprintf(out, cap, "ORIGINAL");
        }
        else if (is_adaptive())
        {
            snprintf(out, cap, "%d-%dm", (int)(draw_min + 0.5f), (int)(draw_max + 0.5f));
        }
        else
        {
            snprintf(out, cap, "%dm", (int)(draw_max + 0.5f));
        }
    }

    bool should_flush_save(uint64_t now_us, bool force) const
    {
        if (!dirty_cfg && !dirty_draw) return false;
        if (force) return true;
        return now_us >= dirty_since_us + 400000ULL;
    }

    void mark_saved(uint64_t now_us, bool cfg_saved, bool draw_saved)
    {
        if (cfg_saved) dirty_cfg = false;
        if (draw_saved) dirty_draw = false;
        if (cfg_saved || draw_saved)
        {
            save_fail_count = 0u;
            saved_banner_until_us = now_us + 2000000ULL;
        }
        if (dirty_cfg || dirty_draw)
        {
            // Back off failed Memory Stick writes (2.0s) and stop retrying after 3
            // consecutive failures until the user edits a setting again.
            if (save_fail_count < 3u) ++save_fail_count;
            if (save_fail_count >= 3u)
            {
                dirty_cfg = false;
                dirty_draw = false;
            }
            else
            {
                dirty_since_us = now_us + 1600000ULL;
            }
        }
    }

    bool show_saved_banner(uint64_t now_us) const
    {
        return saved_banner_until_us > 0u && now_us < saved_banner_until_us && !dirty_cfg && !dirty_draw;
    }

    void apply_distance_value(float dist, uint64_t now_us, bool* out_draw_changed)
    {
        if (dist < PSP_DRAW_DISTANCE_MIN)
        {
            set_draw_range_internal(0.0f, 0.0f);
        }
        else if (adaptive_enabled)
        {
            set_draw_range_internal(psp_qm_adaptive_min_for(dist), dist);
        }
        else
        {
            set_draw_range_internal(dist, dist);
        }
        dirty_draw = true;
        save_fail_count = 0u;
        dirty_since_us = now_us;
        if (out_draw_changed) *out_draw_changed = true;
    }

    void apply_preset(int new_preset, uint64_t now_us, bool* out_draw_changed)
    {
        if (new_preset < 0) new_preset = PSP_PRESET_BUILTIN_COUNT - 1;
        if (new_preset >= PSP_PRESET_BUILTIN_COUNT) new_preset = 0;
        const PspDrawPresetDef& def = psp_qm_presets()[new_preset];
        apply_distance_value(def.dist, now_us, out_draw_changed);
    }

    void set_adaptive(bool enable, uint64_t now_us, bool* out_draw_changed)
    {
        adaptive_enabled = enable;
        dirty_cfg = true;
        save_fail_count = 0u;
        dirty_since_us = now_us;
        if (!is_original())
        {
            apply_distance_value(draw_max, now_us, out_draw_changed);
        }
    }

    void step_distance(int dir, uint64_t now_us, bool* out_draw_changed)
    {
        const int kMin = (int)PSP_DRAW_DISTANCE_MIN;
        const int kMax = (int)PSP_DRAW_DISTANCE_MAX;
        const int kStep = 5;
        float next = 0.0f;
        if (is_original())
        {
            if (dir < 0) next = PSP_DRAW_DISTANCE_MAX;
            else return;
        }
        else
        {
            float base = draw_max;
            if (dir > 0 && metrics.disp_draw_active &&
                metrics.disp_draw_dist > draw_max + 0.5f &&
                metrics.disp_draw_dist <= PSP_DRAW_DISTANCE_MAX)
            {
                base = metrics.disp_draw_dist;
            }
            int cur_i = (int)(base + 0.5f);
            int rem = cur_i % kStep;
            int cand;
            if (rem != 0)
            {
                cand = (dir > 0) ? (cur_i + (kStep - rem)) : (cur_i - rem);
            }
            else
            {
                cand = cur_i + (dir > 0 ? kStep : -kStep);
            }
            if (cand > kMax)
            {
                next = 0.0f; // ORIGINAL
            }
            else
            {
                if (cand < kMin) cand = kMin;
                next = (float)cand;
            }
        }
        apply_distance_value(next, now_us, out_draw_changed);
    }

    void adjust_selected(int dir, uint64_t now_us, bool* out_draw_changed, bool* out_flush_save)
    {
        switch (selected)
        {
        case PSP_QM_ITEM_OVERLAY:
            overlay_mode = (overlay_mode + (dir > 0 ? 1 : (PSP_OVERLAY_COUNT - 1))) % PSP_OVERLAY_COUNT;
            dirty_cfg = true;
            save_fail_count = 0u;
            dirty_since_us = now_us;
            break;
        case PSP_QM_ITEM_CORNER:
            overlay_corner = (overlay_corner + (dir > 0 ? 1 : (PSP_CORNER_COUNT - 1))) % PSP_CORNER_COUNT;
            dirty_cfg = true;
            save_fail_count = 0u;
            dirty_since_us = now_us;
            break;
        case PSP_QM_ITEM_FPS_CAP:
            fps_cap = (fps_cap <= 30) ? 60 : 30;
            dirty_cfg = true;
            save_fail_count = 0u;
            dirty_since_us = now_us;
            break;
        case PSP_QM_ITEM_PRESET:
        {
            int target;
            if (preset_id == PSP_PRESET_CUSTOM)
            {
                // Pick the nearest preset in the requested direction so Custom -> Right/Left feels monotonic.
                const PspDrawPresetDef* defs = psp_qm_presets();
                if (dir > 0)
                {
                    target = PSP_PRESET_ORIGINAL;
                    for (int i = 0; i < PSP_PRESET_BUILTIN_COUNT; ++i)
                    {
                        if (defs[i].dist >= PSP_DRAW_DISTANCE_MIN && defs[i].dist > draw_max + 0.25f)
                        {
                            target = i;
                            break;
                        }
                    }
                }
                else
                {
                    target = 0;
                    for (int i = PSP_PRESET_BUILTIN_COUNT - 1; i >= 0; --i)
                    {
                        if (defs[i].dist >= PSP_DRAW_DISTANCE_MIN && defs[i].dist < draw_max - 0.25f)
                        {
                            target = i;
                            break;
                        }
                    }
                }
            }
            else
            {
                target = preset_id + (dir > 0 ? 1 : -1);
            }
            apply_preset(target, now_us, out_draw_changed);
            break;
        }
        case PSP_QM_ITEM_ADAPTIVE:
            set_adaptive(!adaptive_enabled, now_us, out_draw_changed);
            break;
        case PSP_QM_ITEM_DISTANCE:
            step_distance(dir, now_us, out_draw_changed);
            break;
        case PSP_QM_ITEM_ROCKET_BTN:
            rocket_btn = (rocket_btn + (dir > 0 ? 1 : (PSP_ROCKET_BTN_COUNT - 1))) % PSP_ROCKET_BTN_COUNT;
            dirty_cfg = true;
            save_fail_count = 0u;
            dirty_since_us = now_us;
            break;
        case PSP_QM_ITEM_ROCKET_Y:
            rocket_y_invert = !rocket_y_invert;
            dirty_cfg = true;
            save_fail_count = 0u;
            dirty_since_us = now_us;
            break;
        case PSP_QM_ITEM_STICK:
            stick_soft = !stick_soft;
            dirty_cfg = true;
            save_fail_count = 0u;
            dirty_since_us = now_us;
            break;
        case PSP_QM_ITEM_LANGUAGE:
            if (language_available)
            {
                language_ru = !language_ru;
                language_explicit = true;
                dirty_cfg = true;
                save_fail_count = 0u;
                dirty_since_us = now_us;
            }
            break;
        default:
            break;
        }
        (void)out_flush_save;
    }

    // Returns true when menu owns input (game must receive neutral pad state).
    bool handle_input(uint32_t buttons, float stick_x, float stick_y, uint64_t now_us,
                      uint32_t* out_game_buttons, bool* out_draw_changed, bool* out_flush_save)
    {
        if (out_draw_changed) *out_draw_changed = false;
        if (out_flush_save) *out_flush_save = false;
        anim_us = now_us;

        const bool combo_now = (buttons & PSP_QM_COMBO_MASK) == PSP_QM_COMBO_MASK;
        const bool combo_edge = combo_now && !combo_latched;
        if (!combo_now) combo_latched = false;

        if (combo_edge)
        {
            combo_latched = true;
            if (!open)
            {
                open = true;
                opened_at_us = now_us;
                repeat_dir = 0u;
                repeat_next_us = 0u;
                prev_buttons = buttons;
                if (out_game_buttons) *out_game_buttons = 0u;
                return true;
            }
            else
            {
                open = false;
                swallow_buttons = buttons;
                repeat_dir = 0u;
                prev_buttons = buttons;
                if (out_flush_save && (dirty_cfg || dirty_draw)) *out_flush_save = true;
                if (out_game_buttons) *out_game_buttons = 0u;
                return false;
            }
        }

        if (!open)
        {
            swallow_buttons &= buttons;
            prev_buttons = buttons;
            if (out_game_buttons) *out_game_buttons = buttons & ~swallow_buttons;
            return false;
        }

        // Menu is open: consume all game inputs.
        const uint32_t pressed = buttons & ~prev_buttons;
        prev_buttons = buttons;

        if (pressed & (PSP_QM_BTN_CIRCLE | PSP_QM_BTN_TRIANGLE))
        {
            open = false;
            swallow_buttons = buttons;
            repeat_dir = 0u;
            if (out_flush_save && (dirty_cfg || dirty_draw)) *out_flush_save = true;
            if (out_game_buttons) *out_game_buttons = 0u;
            return false;
        }

        // Build directional state from D-Pad + analog stick (deadzone 72/127).
        uint32_t dir_mask = buttons & (PSP_QM_BTN_UP | PSP_QM_BTN_DOWN | PSP_QM_BTN_LEFT | PSP_QM_BTN_RIGHT);
        if (stick_y < -72.0f) dir_mask |= PSP_QM_BTN_UP;
        else if (stick_y > 72.0f) dir_mask |= PSP_QM_BTN_DOWN;
        if (stick_x < -72.0f) dir_mask |= PSP_QM_BTN_LEFT;
        else if (stick_x > 72.0f) dir_mask |= PSP_QM_BTN_RIGHT;

        // Avoid conflicting opposing directions.
        if ((dir_mask & PSP_QM_BTN_UP) && (dir_mask & PSP_QM_BTN_DOWN))
            dir_mask &= ~(PSP_QM_BTN_UP | PSP_QM_BTN_DOWN);
        if ((dir_mask & PSP_QM_BTN_LEFT) && (dir_mask & PSP_QM_BTN_RIGHT))
            dir_mask &= ~(PSP_QM_BTN_LEFT | PSP_QM_BTN_RIGHT);

        uint32_t nav_trigger = 0u;
        if (dir_mask == 0u)
        {
            repeat_dir = 0u;
            repeat_next_us = 0u;
        }
        else if (dir_mask != repeat_dir)
        {
            repeat_dir = dir_mask;
            repeat_next_us = now_us + 300000ULL;
            nav_trigger = dir_mask;
        }
        else if (now_us >= repeat_next_us)
        {
            repeat_next_us = now_us + 90000ULL;
            nav_trigger = dir_mask;
        }

        if (nav_trigger & PSP_QM_BTN_UP)
        {
            selected = (selected + PSP_QM_ITEM_COUNT - 1) % PSP_QM_ITEM_COUNT;
        }
        else if (nav_trigger & PSP_QM_BTN_DOWN)
        {
            selected = (selected + 1) % PSP_QM_ITEM_COUNT;
        }
        else if (nav_trigger & PSP_QM_BTN_LEFT)
        {
            adjust_selected(-1, now_us, out_draw_changed, out_flush_save);
        }
        else if (nav_trigger & PSP_QM_BTN_RIGHT)
        {
            adjust_selected(+1, now_us, out_draw_changed, out_flush_save);
        }

        if (pressed & PSP_QM_BTN_CROSS)
        {
            if (selected == PSP_QM_ITEM_RESET)
            {
                overlay_mode = PSP_OVERLAY_OFF;
                overlay_corner = PSP_CORNER_TOP_LEFT;
                fps_cap = 60;
                adaptive_enabled = true;
                rocket_btn = PSP_ROCKET_BTN_DDOWN;
                rocket_y_invert = false;
                stick_soft = true;
                set_draw_range_internal(psp_qm_adaptive_min_for(90.0f), 90.0f);
                dirty_cfg = true;
                dirty_draw = true;
                save_fail_count = 0u;
                dirty_since_us = now_us;
                if (out_draw_changed) *out_draw_changed = true;
                if (out_flush_save) *out_flush_save = true;
            }
            else if (selected == PSP_QM_ITEM_DISTANCE && is_original())
            {
                apply_distance_value(90.0f, now_us, out_draw_changed);
            }
            else
            {
                adjust_selected(+1, now_us, out_draw_changed, out_flush_save);
            }
        }

        if (out_game_buttons) *out_game_buttons = 0u;
        return true;
    }
};

// ============================================================================
// Integer fixed-point formatting and overlay vertex-cache key (no newlib %f)
// ============================================================================
inline int psp_qm_to_tenths(float v, int min_tenths, int max_tenths)
{
    if (!(v >= 0.0f)) return min_tenths;
    const float scaled = v * 10.0f + 0.5f;
    if (scaled >= (float)max_tenths) return max_tenths;
    int t = (int)scaled;
    if (t < min_tenths) t = min_tenths;
    if (t > max_tenths) t = max_tenths;
    return t;
}

inline void psp_qm_format_tenths_fixed(char* out, size_t cap, int tenths, int width, const char* suffix)
{
    if (!out || cap == 0u) return;
    if (tenths < 0) tenths = 0;

    char num[16];
    int nlen = 0;
    const int frac = tenths % 10;
    int whole = tenths / 10;
    char rev[12];
    int rlen = 0;
    do
    {
        rev[rlen++] = (char)('0' + (whole % 10));
        whole /= 10;
    } while (whole > 0 && rlen < (int)sizeof(rev));

    for (int i = rlen - 1; i >= 0; --i) num[nlen++] = rev[i];
    num[nlen++] = '.';
    num[nlen++] = (char)('0' + frac);

    size_t pos = 0u;
    const int pad = (width > nlen) ? (width - nlen) : 0;
    for (int i = 0; i < pad && pos + 1u < cap; ++i) out[pos++] = ' ';
    for (int i = 0; i < nlen && pos + 1u < cap; ++i) out[pos++] = num[i];
    if (suffix)
    {
        for (size_t i = 0u; suffix[i] && pos + 1u < cap; ++i) out[pos++] = suffix[i];
    }
    out[pos] = '\0';
}

inline void psp_qm_format_overlay_line2(char* out, size_t cap, int cpu_tenths, int dd_code)
{
    if (!out || cap == 0u) return;

    char dd_part[8];
    if (dd_code >= 40)
    {
        int v = dd_code;
        char rev[8];
        int rlen = 0;
        while (v > 0 && rlen < 6)
        {
            rev[rlen++] = (char)('0' + (v % 10));
            v /= 10;
        }
        int di = 0;
        for (int i = rlen - 1; i >= 0; --i) dd_part[di++] = rev[i];
        dd_part[di++] = 'm';
        dd_part[di] = '\0';
    }
    else if (dd_code == 0)
    {
        strcpy(dd_part, "ORIG");
    }
    else
    {
        strcpy(dd_part, "--");
    }

    char head[20];
    if (cpu_tenths >= 0)
    {
        char num[12];
        psp_qm_format_tenths_fixed(num, sizeof(num), cpu_tenths, 4, "ms");
        size_t hp = 0u;
        head[hp++] = 'C'; head[hp++] = 'P'; head[hp++] = 'U';
        for (size_t i = 0u; num[i] && hp + 1u < sizeof(head); ++i) head[hp++] = num[i];
        head[hp] = '\0';
    }
    else
    {
        strcpy(head, "CPU  --  ");
    }

    size_t pos = 0u;
    for (size_t i = 0u; head[i] && pos + 1u < cap; ++i) out[pos++] = head[i];
    const char* mid = " DD ";
    for (size_t i = 0u; mid[i] && pos + 1u < cap; ++i) out[pos++] = mid[i];
    size_t dlen = 0u;
    for (; dd_part[dlen] && pos + 1u < cap; ++dlen) out[pos++] = dd_part[dlen];
    for (; dlen < 4u && pos + 1u < cap; ++dlen) out[pos++] = ' ';
    out[pos] = '\0';
}

struct PspOverlayCacheKey
{
    int mode;
    int corner;
    int fps_tenths;
    int ms_tenths;
    int cpu_tenths; // -1 when !has_cpu or COMPACT mode
    int dd_code;    // >= 40: meters, 0: ORIG, -1: "--" or COMPACT mode

    bool operator==(const PspOverlayCacheKey& o) const
    {
        return mode == o.mode && corner == o.corner &&
               fps_tenths == o.fps_tenths && ms_tenths == o.ms_tenths &&
               cpu_tenths == o.cpu_tenths && dd_code == o.dd_code;
    }

    bool operator!=(const PspOverlayCacheKey& o) const
    {
        return !(*this == o);
    }
};

inline PspOverlayCacheKey psp_qm_make_overlay_key(const PspQuickMenuState& qm)
{
    PspOverlayCacheKey k;
    k.mode = qm.overlay_mode;
    k.corner = qm.overlay_corner;
    k.fps_tenths = psp_qm_to_tenths(qm.metrics.disp_fps, 0, 999);
    k.ms_tenths = psp_qm_to_tenths(qm.metrics.disp_frame_ms, 0, 9999);
    if (qm.overlay_mode == PSP_OVERLAY_DETAILED)
    {
        k.cpu_tenths = qm.metrics.has_cpu
                           ? psp_qm_to_tenths(qm.metrics.disp_cpu_ms, 0, 9999)
                           : -1;
        if (qm.metrics.disp_draw_active && qm.metrics.disp_draw_dist >= 39.5f)
            k.dd_code = (int)(qm.metrics.disp_draw_dist + 0.5f);
        else if (qm.is_original())
            k.dd_code = 0;
        else
            k.dd_code = -1;
    }
    else
    {
        k.cpu_tenths = -1;
        k.dd_code = -1;
    }
    return k;
}
