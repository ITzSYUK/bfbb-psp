"""Unit tests for the Bikini Bottom Quick Menu (hotkey, slider, presets, persistence, FPS EMA)."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class QuickMenuTests(unittest.TestCase):
    def test_state_machine_hotkey_slider_presets_persistence_and_metrics(self):
        if not shutil.which("g++"):
            self.skipTest("Host G++ unavailable; run in WSL")

        code = r'''
#include "psp_quick_menu.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

int main() {
    PspQuickMenuState qm;
    qm.init(70.0f, 90.0f);
    assert(!qm.open);
    assert(qm.overlay_mode == PSP_OVERLAY_OFF);
    assert(qm.overlay_corner == PSP_CORNER_TOP_LEFT);
    assert(qm.fps_cap == 60);
    assert(qm.adaptive_enabled);
    assert(qm.rocket_btn == PSP_ROCKET_BTN_DDOWN);
    assert(!qm.rocket_y_invert);
    assert(qm.stick_soft);
    assert(qm.preset_id == PSP_PRESET_MED_90);
    assert(qm.is_adaptive() && !qm.is_original());
    assert(!qm.wants_render());

    // Legacy 60-80 config remains valid (CUSTOM preset, adaptive_enabled=true).
    PspQuickMenuState qm_6080;
    qm_6080.init(60.0f, 80.0f);
    assert(qm_6080.adaptive_enabled && qm_6080.preset_id == PSP_PRESET_CUSTOM);
    assert(fabsf(qm_6080.draw_min - 60.0f) < 0.01f && fabsf(qm_6080.draw_max - 80.0f) < 0.01f);

    // Normal gameplay input passes through untouched when menu is closed.
    uint32_t out_btn = 0;
    bool draw_changed = false, flush_save = false;
    uint64_t t = 1000000ULL;
    assert(!qm.handle_input(PSP_QM_BTN_CROSS | PSP_QM_BTN_LTRIGGER, 0.0f, 0.0f, t,
                            &out_btn, &draw_changed, &flush_save));
    assert(out_btn == (PSP_QM_BTN_CROSS | PSP_QM_BTN_LTRIGGER));
    assert(!draw_changed && !flush_save);

    // L + R + SELECT opens menu on rising edge and swallows game buttons.
    t += 16667ULL;
    assert(qm.handle_input(PSP_QM_COMBO_MASK, 80.0f, -80.0f, t,
                           &out_btn, &draw_changed, &flush_save));
    assert(qm.open && qm.wants_render() && out_btn == 0u);

    // Holding L + R + SELECT must not immediately re-close the menu.
    t += 16667ULL;
    assert(qm.handle_input(PSP_QM_COMBO_MASK, 0.0f, 0.0f, t,
                           &out_btn, &draw_changed, &flush_save));
    assert(qm.open && out_btn == 0u);

    // Release combo, then toggle FPS Overlay: OFF -> COMPACT -> DETAILED.
    t += 16667ULL;
    assert(qm.handle_input(0u, 0.0f, 0.0f, t, &out_btn, &draw_changed, &flush_save));
    assert(qm.selected == PSP_QM_ITEM_OVERLAY);

    t += 16667ULL;
    assert(qm.handle_input(PSP_QM_BTN_RIGHT, 0.0f, 0.0f, t, &out_btn, &draw_changed, &flush_save));
    assert(qm.overlay_mode == PSP_OVERLAY_COMPACT && qm.dirty_cfg && !qm.dirty_draw);
    t += 16667ULL;
    assert(qm.handle_input(0u, 0.0f, 0.0f, t, &out_btn, &draw_changed, &flush_save));
    t += 16667ULL;
    assert(qm.handle_input(PSP_QM_BTN_CROSS, 0.0f, 0.0f, t, &out_btn, &draw_changed, &flush_save));
    assert(qm.overlay_mode == PSP_OVERLAY_DETAILED);

    // Debounced save waits 400 ms unless forced.
    assert(!qm.should_flush_save(t + 200000ULL, false));
    assert(qm.should_flush_save(t + 400000ULL, false));
    assert(qm.should_flush_save(t + 1000ULL, true));

    // Move down to Overlay Pos and cycle corner with analog stick right.
    t += 20000ULL;
    assert(qm.handle_input(PSP_QM_BTN_DOWN, 0.0f, 0.0f, t, &out_btn, &draw_changed, &flush_save));
    assert(qm.selected == PSP_QM_ITEM_CORNER);
    t += 20000ULL;
    assert(qm.handle_input(0u, 100.0f, 0.0f, t, &out_btn, &draw_changed, &flush_save));
    assert(qm.overlay_corner == PSP_CORNER_TOP_RIGHT);

    // Move down to FPS Limit and toggle 60 -> 30 -> 60 -> 30.
    t += 20000ULL;
    assert(qm.handle_input(PSP_QM_BTN_DOWN, 0.0f, 0.0f, t, &out_btn, &draw_changed, &flush_save));
    assert(qm.selected == PSP_QM_ITEM_FPS_CAP);
    t += 20000ULL;
    assert(qm.handle_input(PSP_QM_BTN_RIGHT, 0.0f, 0.0f, t, &out_btn, &draw_changed, &flush_save));
    assert(qm.fps_cap == 30 && qm.dirty_cfg && !draw_changed);

    // Move down to Draw Preset and verify strict ascending order:
    // LOW (60m) -> MEDIUM (90m) -> HIGH (120m) -> HIGH+ (150m) -> ULTRA (190m) -> ULTRA+ (230m) -> ORIGINAL.
    t += 20000ULL;
    assert(qm.handle_input(PSP_QM_BTN_DOWN, 0.0f, 0.0f, t, &out_btn, &draw_changed, &flush_save));
    assert(qm.selected == PSP_QM_ITEM_PRESET);
    const float expected_dists[] = { 120.0f, 150.0f, 190.0f, 230.0f };
    const int expected_ids[] = {
        PSP_PRESET_HIGH_120, PSP_PRESET_HIGHP_150, PSP_PRESET_ULTRA_190, PSP_PRESET_ULTRAP_230
    };
    for (int k = 0; k < 4; ++k) {
        t += 20000ULL;
        assert(qm.handle_input(0u, 0.0f, 0.0f, t, &out_btn, &draw_changed, &flush_save));
        t += 20000ULL;
        assert(qm.handle_input(PSP_QM_BTN_RIGHT, 0.0f, 0.0f, t, &out_btn, &draw_changed, &flush_save));
        assert(draw_changed && qm.preset_id == expected_ids[k]);
        assert(fabsf(qm.draw_max - expected_dists[k]) < 0.01f);
        assert(qm.is_adaptive() && fabsf(qm.draw_min - psp_qm_adaptive_min_for(expected_dists[k])) < 0.01f);
    }
    // Step right from ULTRA+ (230m) -> ORIGINAL -> wraps to LOW (60m) with adaptive ON (40-60).
    t += 20000ULL;
    assert(qm.handle_input(0u, 0.0f, 0.0f, t, &out_btn, &draw_changed, &flush_save));
    t += 20000ULL;
    assert(qm.handle_input(PSP_QM_BTN_RIGHT, 0.0f, 0.0f, t, &out_btn, &draw_changed, &flush_save));
    assert(draw_changed && qm.is_original() && qm.preset_id == PSP_PRESET_ORIGINAL && qm.adaptive_enabled);
    t += 20000ULL;
    assert(qm.handle_input(0u, 0.0f, 0.0f, t, &out_btn, &draw_changed, &flush_save));
    t += 20000ULL;
    assert(qm.handle_input(PSP_QM_BTN_RIGHT, 0.0f, 0.0f, t, &out_btn, &draw_changed, &flush_save));
    assert(draw_changed && qm.preset_id == PSP_PRESET_LOW_60);
    assert(fabsf(qm.draw_min - 40.0f) < 0.01f && fabsf(qm.draw_max - 60.0f) < 0.01f);

    // Move down to Adaptive DD: toggle OFF -> fixed 60m, keep preset LOW (60m).
    t += 20000ULL;
    assert(qm.handle_input(PSP_QM_BTN_DOWN, 0.0f, 0.0f, t, &out_btn, &draw_changed, &flush_save));
    assert(qm.selected == PSP_QM_ITEM_ADAPTIVE);
    t += 20000ULL;
    assert(qm.handle_input(PSP_QM_BTN_RIGHT, 0.0f, 0.0f, t, &out_btn, &draw_changed, &flush_save));
    assert(draw_changed && !qm.adaptive_enabled && !qm.is_adaptive());
    assert(fabsf(qm.draw_min - 60.0f) < 0.01f && fabsf(qm.draw_max - 60.0f) < 0.01f);
    assert(qm.preset_id == PSP_PRESET_LOW_60);

    // Move down to Draw Distance slider: manual +5 step -> 65m (CUSTOM), then walk up to 250m -> ORIGINAL.
    t += 20000ULL;
    assert(qm.handle_input(PSP_QM_BTN_DOWN, 0.0f, 0.0f, t, &out_btn, &draw_changed, &flush_save));
    assert(qm.selected == PSP_QM_ITEM_DISTANCE);
    t += 20000ULL;
    assert(qm.handle_input(PSP_QM_BTN_RIGHT, 0.0f, 0.0f, t, &out_btn, &draw_changed, &flush_save));
    assert(draw_changed && !qm.is_adaptive() && fabsf(qm.draw_max - 65.0f) < 0.01f);
    assert(qm.preset_id == PSP_PRESET_CUSTOM);

    // Auto-repeat holding RIGHT walks 65 -> 70 -> ... -> 230 (ULTRA+) -> ... -> 250 -> ORIGINAL (0).
    t += 310000ULL;
    assert(qm.handle_input(PSP_QM_BTN_RIGHT, 0.0f, 0.0f, t, &out_btn, &draw_changed, &flush_save));
    assert(draw_changed && fabsf(qm.draw_max - 70.0f) < 0.01f);
    for (int step = 0; step < 32; ++step) {
        t += 95000ULL;
        assert(qm.handle_input(PSP_QM_BTN_RIGHT, 0.0f, 0.0f, t, &out_btn, &draw_changed, &flush_save));
    }
    assert(fabsf(qm.draw_max - 230.0f) < 0.01f && qm.preset_id == PSP_PRESET_ULTRAP_230);
    for (int step = 0; step < 4; ++step) {
        t += 95000ULL;
        assert(qm.handle_input(PSP_QM_BTN_RIGHT, 0.0f, 0.0f, t, &out_btn, &draw_changed, &flush_save));
    }
    assert(fabsf(qm.draw_max - 250.0f) < 0.01f && qm.preset_id == PSP_PRESET_CUSTOM);
    t += 95000ULL;
    assert(qm.handle_input(PSP_QM_BTN_RIGHT, 0.0f, 0.0f, t, &out_btn, &draw_changed, &flush_save));
    assert(qm.is_original() && qm.preset_id == PSP_PRESET_ORIGINAL);

    // Stepping LEFT from ORIGINAL lands cleanly back on 250m.
    t += 20000ULL;
    assert(qm.handle_input(PSP_QM_BTN_LEFT, 0.0f, 0.0f, t, &out_btn, &draw_changed, &flush_save));
    assert(!qm.is_original() && fabsf(qm.draw_max - 250.0f) < 0.01f);

    // Stepping down to 40m clamps cleanly at 40m.
    for (int step = 0; step < 48; ++step) {
        t += 95000ULL;
        qm.handle_input(PSP_QM_BTN_LEFT, 0.0f, 0.0f, t, &out_btn, &draw_changed, &flush_save);
    }
    assert(fabsf(qm.draw_min - 40.0f) < 0.01f && fabsf(qm.draw_max - 40.0f) < 0.01f);

    // Move down to Rocket Btn, Rocket Y, and Stick Curve, cycle all, and verify persistence.
    t += 20000ULL;
    assert(qm.handle_input(PSP_QM_BTN_DOWN, 0.0f, 0.0f, t, &out_btn, &draw_changed, &flush_save));
    assert(qm.selected == PSP_QM_ITEM_ROCKET_BTN);
    t += 20000ULL;
    assert(qm.handle_input(PSP_QM_BTN_RIGHT, 0.0f, 0.0f, t, &out_btn, &draw_changed, &flush_save));
    assert(qm.rocket_btn == PSP_ROCKET_BTN_DUP && qm.dirty_cfg);
    t += 20000ULL;
    assert(qm.handle_input(PSP_QM_BTN_DOWN, 0.0f, 0.0f, t, &out_btn, &draw_changed, &flush_save));
    assert(qm.selected == PSP_QM_ITEM_ROCKET_Y);
    t += 20000ULL;
    assert(qm.handle_input(PSP_QM_BTN_RIGHT, 0.0f, 0.0f, t, &out_btn, &draw_changed, &flush_save));
    assert(qm.rocket_y_invert && qm.dirty_cfg);
    t += 20000ULL;
    assert(qm.handle_input(PSP_QM_BTN_DOWN, 0.0f, 0.0f, t, &out_btn, &draw_changed, &flush_save));
    assert(qm.selected == PSP_QM_ITEM_STICK);
    t += 20000ULL;
    assert(qm.handle_input(PSP_QM_BTN_RIGHT, 0.0f, 0.0f, t, &out_btn, &draw_changed, &flush_save));
    assert(!qm.stick_soft && qm.dirty_cfg);

    // Move down to Language and toggle it, then Reset Defaults wraps to item 0.
    qm.language_available = true;
    t += 20000ULL;
    assert(qm.handle_input(PSP_QM_BTN_DOWN, 0.0f, 0.0f, t, &out_btn, &draw_changed, &flush_save));
    assert(qm.selected == PSP_QM_ITEM_LANGUAGE);
    t += 20000ULL;
    assert(qm.handle_input(PSP_QM_BTN_RIGHT, 0.0f, 0.0f, t, &out_btn, &draw_changed, &flush_save));
    assert(qm.language_ru && qm.dirty_cfg);

    // Reset Defaults is the last menu item (no Close Menu row); pressing DOWN wraps to item 0.
    t += 20000ULL;
    assert(qm.handle_input(PSP_QM_BTN_DOWN, 0.0f, 0.0f, t, &out_btn, &draw_changed, &flush_save));
    assert(qm.selected == PSP_QM_ITEM_RESET);
    t += 20000ULL;
    assert(qm.handle_input(0u, 0.0f, 0.0f, t, &out_btn, &draw_changed, &flush_save));
    t += 20000ULL;
    assert(qm.handle_input(PSP_QM_BTN_DOWN, 0.0f, 0.0f, t, &out_btn, &draw_changed, &flush_save));
    assert(qm.selected == PSP_QM_ITEM_OVERLAY);

    // Persistence round-trip for quickmenu.cfg and drawdistance.txt (fixed, adaptive, original).
    char cfg_buf[256], dd_buf[64];
    qm.format_cfg(cfg_buf, sizeof(cfg_buf));
    PspQuickMenuState qm2;
    qm2.init(0.0f, 0.0f);
    qm2.parse_cfg(cfg_buf);
    assert(qm2.overlay_mode == PSP_OVERLAY_DETAILED);
    assert(qm2.overlay_corner == PSP_CORNER_TOP_RIGHT);
    assert(qm2.fps_cap == 30);
    assert(!qm2.adaptive_enabled);
    assert(qm2.rocket_btn == PSP_ROCKET_BTN_DUP);
    assert(qm2.rocket_y_invert);
    assert(!qm2.stick_soft);

    // Backwards-compatible parse of legacy quickmenu.cfg keeps fps_cap=60 and rocket/stick defaults.
    PspQuickMenuState qm_legacy;
    qm_legacy.init(60.0f, 80.0f);
    qm_legacy.parse_cfg("overlay=compact\ncorner=top-left\n");
    assert(qm_legacy.overlay_mode == PSP_OVERLAY_COMPACT);
    assert(qm_legacy.fps_cap == 60);
    assert(qm_legacy.adaptive_enabled);
    assert(qm_legacy.rocket_btn == PSP_ROCKET_BTN_DDOWN);
    assert(!qm_legacy.rocket_y_invert);
    assert(qm_legacy.stick_soft);

    qm.format_draw_distance_file(dd_buf, sizeof(dd_buf));
    float pmin = 0.0f, pmax = 0.0f;
    assert(psp_parse_draw_distance_range(dd_buf, pmin, pmax) && pmin == 40.0f && pmax == 40.0f);

    // Adaptive ON + MEDIUM (90m) writes 70-90; Adaptive OFF + ULTRA+ (230m) writes 230.
    qm.set_adaptive(true, t, &draw_changed);
    qm.apply_preset(PSP_PRESET_MED_90, t, &draw_changed);
    qm.format_draw_distance_file(dd_buf, sizeof(dd_buf));
    assert(psp_parse_draw_distance_range(dd_buf, pmin, pmax) && pmin == 70.0f && pmax == 90.0f);
    assert(qm.preset_id == PSP_PRESET_MED_90);

    qm.set_adaptive(false, t, &draw_changed);
    qm.apply_preset(PSP_PRESET_ULTRAP_230, t, &draw_changed);
    assert(draw_changed && !qm.is_adaptive() && !qm.is_original());
    assert(fabsf(qm.draw_min - 230.0f) < 0.01f && fabsf(qm.draw_max - 230.0f) < 0.01f);
    assert(qm.preset_id == PSP_PRESET_ULTRAP_230);
    assert(psp_qm_match_preset(230.0f, 230.0f) == PSP_PRESET_ULTRAP_230);
    qm.format_draw_distance_file(dd_buf, sizeof(dd_buf));
    assert(psp_parse_draw_distance_range(dd_buf, pmin, pmax) && pmin == 230.0f && pmax == 230.0f);

    qm.apply_preset(PSP_PRESET_ORIGINAL, t, &draw_changed);
    qm.format_draw_distance_file(dd_buf, sizeof(dd_buf));
    assert(!psp_parse_draw_distance_range(dd_buf, pmin, pmax) && pmin == 0.0f && pmax == 0.0f);

    // Reset Defaults via CROSS restores fps_cap=60, adaptive=ON, MEDIUM (70-90m).
    qm.selected = PSP_QM_ITEM_RESET;
    t += 20000ULL;
    assert(qm.handle_input(0u, 0.0f, 0.0f, t, &out_btn, &draw_changed, &flush_save));
    t += 20000ULL;
    assert(qm.handle_input(PSP_QM_BTN_CROSS, 0.0f, 0.0f, t, &out_btn, &draw_changed, &flush_save));
    assert(qm.fps_cap == 60 && qm.adaptive_enabled && qm.preset_id == PSP_PRESET_MED_90);
    assert(fabsf(qm.draw_min - 70.0f) < 0.01f && fabsf(qm.draw_max - 90.0f) < 0.01f);
    assert(draw_changed && flush_save);

    // Closing with Circle flushes pending saves and swallows Circle until release.
    t += 20000ULL;
    assert(qm.handle_input(0u, 0.0f, 0.0f, t, &out_btn, &draw_changed, &flush_save));
    t += 20000ULL;
    assert(!qm.handle_input(PSP_QM_BTN_CIRCLE, 0.0f, 0.0f, t, &out_btn, &draw_changed, &flush_save));
    assert(!qm.open && flush_save && out_btn == 0u);
    qm.mark_saved(t, true, true);
    assert(!qm.dirty_cfg && !qm.dirty_draw && qm.show_saved_banner(t + 500000ULL));
    assert(!qm.show_saved_banner(t + 2500000ULL));

    // Holding Circle right after closing does not leak Circle to the game.
    t += 16667ULL;
    assert(!qm.handle_input(PSP_QM_BTN_CIRCLE | PSP_QM_BTN_CROSS, 0.0f, 0.0f, t,
                            &out_btn, &draw_changed, &flush_save));
    assert(out_btn == PSP_QM_BTN_CROSS);
    t += 16667ULL;
    assert(!qm.handle_input(0u, 0.0f, 0.0f, t, &out_btn, &draw_changed, &flush_save));
    t += 16667ULL;
    assert(!qm.handle_input(PSP_QM_BTN_CIRCLE, 0.0f, 0.0f, t, &out_btn, &draw_changed, &flush_save));
    assert(out_btn == PSP_QM_BTN_CIRCLE);

    // FPS & frame-time EMA ignores >500ms load stalls and converges cleanly to 30 FPS.
    qm.metrics.reset();
    uint64_t mt = 1000000ULL;
    qm.metrics.on_present(mt, 0u, 72.0f, true);
    for (int f = 0; f < 20; ++f) {
        mt += 33333ULL;
        qm.metrics.note_cpu_sample(mt, 22000u);
        qm.metrics.on_present(mt, 0u, 72.0f, true);
    }
    assert(fabsf(qm.metrics.disp_fps - 30.0f) < 0.2f);
    assert(fabsf(qm.metrics.disp_frame_ms - 33.33f) < 0.2f);
    assert(fabsf(qm.metrics.disp_cpu_ms - 22.0f) < 0.2f);
    assert(qm.metrics.disp_draw_active && fabsf(qm.metrics.disp_draw_dist - 72.0f) < 0.01f);
    // Loading pause of 2 seconds must not corrupt FPS.
    mt += 2000000ULL;
    qm.metrics.on_present(mt, 0u, 72.0f, true);
    assert(fabsf(qm.metrics.disp_fps - 30.0f) < 0.2f);

    // Integer fixed-point overlay formatting must match snprintf("%4.1f"/"%5.1f") exactly.
    char got[32], ref[32];
    const float fps_vals[] = { 0.0f, 9.5f, 9.96f, 27.5f, 30.0f, 59.94f, 99.9f };
    for (size_t i = 0; i < sizeof(fps_vals) / sizeof(fps_vals[0]); ++i) {
        int t10 = psp_qm_to_tenths(fps_vals[i], 0, 999);
        psp_qm_format_tenths_fixed(got, sizeof(got), t10, 4, " FPS");
        snprintf(ref, sizeof(ref), "%4.1f FPS", (double)(t10 * 0.1f));
        assert(strcmp(got, ref) == 0);
    }
    const float ms_vals[] = { 0.0f, 8.4f, 33.33f, 99.95f, 123.4f };
    for (size_t i = 0; i < sizeof(ms_vals) / sizeof(ms_vals[0]); ++i) {
        int t10 = psp_qm_to_tenths(ms_vals[i], 0, 9999);
        psp_qm_format_tenths_fixed(got, sizeof(got), t10, 5, "ms");
        snprintf(ref, sizeof(ref), "%5.1fms", (double)(t10 * 0.1f));
        assert(strcmp(got, ref) == 0);
    }
    assert(psp_qm_to_tenths(-5.0f, 0, 999) == 0);
    assert(psp_qm_to_tenths(NAN, 0, 999) == 0);
    assert(psp_qm_to_tenths(500.0f, 0, 999) == 999);

    // Line 2 formatting matches DETAILED overlay layout.
    psp_qm_format_overlay_line2(got, sizeof(got), 220, 80);
    assert(strcmp(got, "CPU22.0ms DD 80m ") == 0);
    psp_qm_format_overlay_line2(got, sizeof(got), 85, 120);
    assert(strcmp(got, "CPU 8.5ms DD 120m") == 0);
    psp_qm_format_overlay_line2(got, sizeof(got), -1, 0);
    assert(strcmp(got, "CPU  --   DD ORIG") == 0);
    psp_qm_format_overlay_line2(got, sizeof(got), -1, -1);
    assert(strcmp(got, "CPU  --   DD --  ") == 0);

    // Overlay cache key ignores draw_distance churn in COMPACT mode, tracks it in DETAILED mode.
    qm.overlay_mode = PSP_OVERLAY_COMPACT;
    qm.metrics.disp_fps = 30.0f;
    qm.metrics.disp_frame_ms = 33.3f;
    qm.metrics.disp_draw_active = true;
    qm.metrics.disp_draw_dist = 64.0f;
    PspOverlayCacheKey k1 = psp_qm_make_overlay_key(qm);
    qm.metrics.disp_draw_dist = 78.0f;
    PspOverlayCacheKey k2 = psp_qm_make_overlay_key(qm);
    assert(k1 == k2);
    qm.metrics.disp_fps = 29.9f;
    PspOverlayCacheKey k3 = psp_qm_make_overlay_key(qm);
    assert(k1 != k3);

    qm.overlay_mode = PSP_OVERLAY_DETAILED;
    PspOverlayCacheKey d1 = psp_qm_make_overlay_key(qm);
    qm.metrics.disp_draw_dist = 64.0f;
    PspOverlayCacheKey d2 = psp_qm_make_overlay_key(qm);
    assert(d1 != d2);
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "qm_test.cpp"
            exe = Path(tmp) / "qm_test"
            src.write_text(code, encoding="utf-8")
            res = subprocess.run(
                ["g++", "-std=c++98", "-O2", "-Wall", "-Wextra",
                 "-fsanitize=address,undefined",
                 "-I", str(ROOT / "src/port/include"),
                 str(src), "-o", str(exe)],
                capture_output=True, text=True,
            )
            self.assertEqual(res.returncode, 0, res.stderr)
            run = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, run.stderr)

    def test_gu_renderer_uses_cache_coherent_publish(self):
        src = (ROOT / "src/port/rw/psp_quick_menu_gu.cpp").read_text(encoding="utf-8")
        self.assertIn('#include "psp_cache_handoff.h"', src)
        self.assertIn("psp_cache::publish(", src)
        self.assertIn("platform_ms_io_lock()", src)
        self.assertIn("platform_power_suspended()", src)
        # Never allocate QuickMenu/overlay vertices out of the GE display list.
        self.assertNotIn("sceGuGetMemory", src)
        # Overlay must not invoke newlib float snprintf on the hot present path.
        self.assertNotIn('"%4.1f', src)
        self.assertNotIn('"%5.1f', src)
        # Every sceGuDrawArray vertex pointer must come from psp_cache::publish().
        draws = [line.strip() for line in src.splitlines() if "sceGuDrawArray(" in line]
        self.assertGreaterEqual(len(draws), 6)
        self.assertEqual(src.count("psp_cache::publish("), len(draws))


if __name__ == "__main__":
    unittest.main()
