#include "psp_localization.h"
#include "rw_psp_internal.h"

extern "C" {
#include "platform.h"
}

#include "xFont.h"
#include "xstransvc.h"
#include "xTextAsset.h"
#include "zGlobals.h"
#include "zScene.h"
#include "zUIFont.h"

#include <pspkernel.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern zGlobals globals;
extern "C" void psp_textbox_refresh_loc(void* tb_ptr);
extern "C" void psp_talkbox_refresh_loc(void);
extern "C" void psp_combo_refresh_loc(void);
extern "C" void psp_hud_text_refresh_loc(void* widget_ptr);

namespace
{
uint8_t* s_buf = NULL;
size_t s_buf_size = 0u;
PspLocBundle s_bundle;
bool s_loaded = false;
int s_lang = PSP_LOC_LANG_EN;
bool s_lang_explicit = false;
bool s_fonts_patched = false;

bool try_load_file(const char* path)
{
    if (!path || !path[0]) return false;
    FILE* f = fopen(path, "rb");
    if (!f) return false;

    if (fseek(f, 0, SEEK_END) != 0)
    {
        fclose(f);
        return false;
    }
    long sz = ftell(f);
    if (sz < (long)sizeof(PspLocHeader) || sz > 2 * 1024 * 1024)
    {
        fclose(f);
        return false;
    }
    if (fseek(f, 0, SEEK_SET) != 0)
    {
        fclose(f);
        return false;
    }

    uint8_t* mem = (uint8_t*)malloc((size_t)sz);
    if (!mem)
    {
        fclose(f);
        return false;
    }

    size_t got = fread(mem, 1, (size_t)sz, f);
    fclose(f);
    if (got != (size_t)sz)
    {
        free(mem);
        return false;
    }

    PspLocBundle parsed;
    if (!parsed.parse(mem, (size_t)sz))
    {
        platform_log("Loc: invalid ru_loc.bin at %s (%ld bytes)", path, sz);
        free(mem);
        return false;
    }

    s_buf = mem;
    s_buf_size = (size_t)sz;
    s_bundle = parsed;
    s_loaded = true;
    // Default to English unless user explicitly chose Russian in quickmenu.cfg.
    if (!s_lang_explicit)
    {
        s_lang = PSP_LOC_LANG_EN;
    }
    platform_log("Loc: loaded %s (%u bytes, ru_texts=%u, en_psp=%u, fonts=%u, lang=%s)",
                 path, (unsigned)sz, (unsigned)s_bundle.text_count,
                 (unsigned)s_bundle.en_text_count,
                 (unsigned)s_bundle.font_count,
                 (s_lang == PSP_LOC_LANG_RU) ? "RU" : "EN");
    return true;
}
} // namespace

extern "C" void psp_loc_init(void)
{
    if (s_loaded) return;
    static const char* const kPaths[] = {
        "ru_loc.bin",
        "data/ru_loc.bin",
        "ms0:/PSP/GAME/BFBB_HB02/ru_loc.bin",
        "ms0:/PSP/GAME/BFBB_HB02/data/ru_loc.bin",
        "host0:/ru_loc.bin",
        "host0:/data/ru_loc.bin"
    };
    for (size_t i = 0; i < sizeof(kPaths) / sizeof(kPaths[0]); ++i)
    {
        if (try_load_file(kPaths[i]))
        {
            return;
        }
    }
    platform_log("Loc: ru_loc.bin not found yet (defaulting to EN until data dir probed)");
}

extern "C" void psp_loc_try_load_from_dir(const char* dir)
{
    if (s_loaded || !dir || !dir[0]) return;
    char path[256];
    snprintf(path, sizeof(path), "%s/ru_loc.bin", dir);
    try_load_file(path);
}

extern "C" void psp_loc_shutdown(void)
{
    if (s_buf)
    {
        free(s_buf);
        s_buf = NULL;
    }
    s_buf_size = 0u;
    s_bundle.reset();
    s_loaded = false;
    s_fonts_patched = false;
}

extern "C" int psp_loc_has_bundle(void)
{
    return s_loaded ? 1 : 0;
}

extern "C" int psp_loc_is_russian(void)
{
    return (s_loaded && s_fonts_patched && s_lang == PSP_LOC_LANG_RU) ? 1 : 0;
}

extern "C" int psp_loc_get_language(void)
{
    return (s_loaded && s_lang == PSP_LOC_LANG_RU) ? PSP_LOC_LANG_RU : PSP_LOC_LANG_EN;
}

extern "C" void psp_loc_refresh_scene_text(void)
{
    xtextbox::clear_layout_cache();

    zScene* s = globals.sceneCur;
    if (!s) return;

    U32 ui_count = s->baseCount[eBaseTypeUIFont];
    if (ui_count > 0u && s->baseList[eBaseTypeUIFont])
    {
        zUIFont* uis = (zUIFont*)s->baseList[eBaseTypeUIFont];
        for (U32 i = 0; i < ui_count; ++i)
        {
            if (uis[i].text_id != 0u)
            {
                xTextAsset* ta = (xTextAsset*)xSTFindAsset(uis[i].text_id, NULL);
                if (ta)
                {
                    uis[i].text = xTextAssetGetText(ta);
                }
            }
        }
    }

    U32 tb_count = s->baseCount[eBaseTypeTextBox];
    if (tb_count > 0u && s->baseList[eBaseTypeTextBox])
    {
        // ztextbox size is owned by the engine TU; iterate via base pointers stored by zScene.
        for (U32 i = 0; i < s->num_base; ++i)
        {
            if (s->base[i] && s->base[i]->baseType == eBaseTypeTextBox)
            {
                psp_textbox_refresh_loc(s->base[i]);
            }
        }
    }

    if (s->baseCount[eBaseTypeTalkBox] > 0u && s->baseList[eBaseTypeTalkBox])
    {
        psp_talkbox_refresh_loc();
    }

    if (s->baseCount[eBaseTypeHUD_text] > 0u && s->baseList[eBaseTypeHUD_text])
    {
        for (U32 i = 0; i < s->num_base; ++i)
        {
            if (s->base[i] && s->base[i]->baseType == eBaseTypeHUD_text)
            {
                psp_hud_text_refresh_loc(s->base[i] + 1);
            }
        }
    }

    psp_combo_refresh_loc();
    xtextbox::clear_layout_cache();

    platform_log("Loc: refreshed scene text (lang=%s, uif=%u, tb=%u, talk=%u, hud_txt=%u)",
                 (s_lang == PSP_LOC_LANG_RU) ? "RU" : "EN",
                 (unsigned)ui_count,
                 (unsigned)tb_count,
                 (unsigned)s->baseCount[eBaseTypeTalkBox],
                 (unsigned)s->baseCount[eBaseTypeHUD_text]);
}

extern "C" void psp_loc_set_language(int lang)
{
    s_lang_explicit = true;
    const int next = (lang == PSP_LOC_LANG_RU && s_loaded) ? PSP_LOC_LANG_RU : PSP_LOC_LANG_EN;
    if (s_lang != next)
    {
        s_lang = next;
        platform_log("Loc: language switched to %s", (s_lang == PSP_LOC_LANG_RU) ? "RU" : "EN");
        psp_loc_refresh_scene_text();
    }
}

extern "C" void* psp_loc_override_text_asset(uint32_t scene_id, uint32_t asset_id, uint32_t* out_size)
{
    if (!s_loaded) return NULL;
    if (psp_loc_is_russian())
    {
        return (void*)s_bundle.find_text(scene_id, asset_id, out_size);
    }
    return (void*)s_bundle.find_en_text(scene_id, asset_id, out_size);
}

extern "C" int psp_loc_apply_font_texture(uint32_t tex_id, void* rw_texture)
{
    if (!s_loaded || !rw_texture) return 0;

    const uint8_t* clut = NULL;
    const uint8_t* pixels = NULL;
    const PspLocFontEntry* meta = s_bundle.find_font(tex_id, &clut, &pixels);
    if (!meta || !clut || !pixels) return 0;

    RwTexture* tex = (RwTexture*)rw_texture;
    RwRaster* ras = RwTextureGetRaster(tex);
    if (!ras) return 0;

    PspRasterWrap* rw = (PspRasterWrap*)ras;

    // Allocate 64-byte CLUT + T4 pixel data via RwMalloc so RwRasterDestroy frees cleanly.
    const size_t clut_bytes = 64u;
    const size_t total_bytes = clut_bytes + (size_t)meta->pixels_size;
    void* blob = RwMalloc(total_bytes);
    if (!blob) return 0;

    memcpy(blob, clut, clut_bytes);
    memcpy((uint8_t*)blob + clut_bytes, pixels, meta->pixels_size);

    // Snap >=252 CLUT alpha to 255 (matching rw_stream.cpp).
    uint8_t* pal = (uint8_t*)blob;
    for (uint32_t ci = 0; ci < 16u; ++ci)
    {
        if (pal[ci * 4u + 3u] >= 252u) pal[ci * 4u + 3u] = 255u;
    }

    if (rw->owned_blob)
    {
        RwFree(rw->owned_blob);
    }

    rw->owned_blob = blob;
    rw->vram_pixels = NULL;
    rw->vram_gen = 0u;
    rw->vram_has_mips = 0u;
    rw->vram_block_idx = 0xFFFFu;

    rw->gu_psm = 4u; // GU_PSM_T4
    rw->swizzled = (meta->flags & PSP_LOC_FONT_FLAG_SWIZ) ? 1u : 0u;
    rw->mip_count = 1u;
    rw->clut_count = 16u;
    rw->pixel_bytes = meta->pixels_size;
    rw->has_alpha = 1u;

    ras->width = (RwInt32)meta->width;
    ras->height = (RwInt32)meta->height;
    ras->depth = 4;
    ras->stride = (RwInt32)(meta->width / 2u);
    ras->originalWidth = ras->width;
    ras->originalHeight = ras->height;
    ras->palette = (RwUInt8*)blob;
    ras->cpPixels = (RwUInt8*)blob + clut_bytes;
    ras->originalPixels = ras->cpPixels;

    sceKernelDcacheWritebackRange(blob, total_bytes);
    s_fonts_patched = true;

    platform_log("Loc: patched font tex 0x%08X -> %ux%u T4 (swz=%u, %u bytes)",
                 (unsigned)tex_id, (unsigned)meta->width, (unsigned)meta->height,
                 (unsigned)rw->swizzled, (unsigned)total_bytes);
    return 1;
}

// ============================================================================
// Localized hardcoded engine strings (CP1251 byte literals)
// ============================================================================

extern "C" const char* psp_loc_sys_empty(void)
{
    // "Пусто" in CP1251
    static const char kRu[] = "\xCF\xF3\xF1\xF2\xEE";
    return psp_loc_is_russian() ? kRu : "Empty";
}

extern "C" const char* psp_loc_sys_corrupt_save(void)
{
    // "Повреждённый файл сохранения\n\n" in CP1251
    static const char kRu[] = "\xCF\xEE\xE2\xF0\xE5\xE6\xE4\xB8\xED\xED\xFB\xE9 \xF4\xE0\xE9\xEB \xF1\xEE\xF5\xF0\xE0\xED\xE5\xED\xE8\xFF\n\n";
    return psp_loc_is_russian() ? kRu : "Corrupt Save File\n\n";
}

extern "C" const char* psp_loc_sys_mc_access(int state_idx)
{
    static const char* const kEn[4] = {
        "Accessing Memory Stick",
        "Loading data",
        "Saving data",
        "Formatting Memory Stick"
    };
    static const char* const kRu[4] = {
        // "Доступ к Memory Stick"
        "\xC4\xEE\xF1\xF2\xF3\xEF \xEA Memory Stick",
        // "Загрузка данных"
        "\xC7\xE0\xE3\xF0\xF3\xE7\xEA\xE0 \xE4\xE0\xED\xED\xFB\xF5",
        // "Сохранение данных"
        "\xD1\xEE\xF5\xF0\xE0\xED\xE5\xED\xE8\xE5 \xE4\xE0\xED\xED\xFB\xF5",
        // "Форматирование Memory Stick"
        "\xD4\xEE\xF0\xEC\xE0\xF2\xE8\xF0\xEE\xE2\xE0\xED\xE8\xE5 Memory Stick"
    };
    if (state_idx < 0 || state_idx >= 4) state_idx = 0;
    return psp_loc_is_russian() ? kRu[state_idx] : kEn[state_idx];
}

extern "C" const char* psp_loc_sys_a_or_b(void)
{
    // "1 или 2" in CP1251
    static const char kRu[] = "1 \xE8\xEB\xE8 2";
    return psp_loc_is_russian() ? kRu : "1 or 2";
}

extern "C" const char* psp_loc_sys_block_word(int count)
{
    return psp_loc_select_block_word(count, psp_loc_is_russian());
}
