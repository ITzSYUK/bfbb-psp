#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

// ============================================================================
// PSP Runtime Russian Localization Bundle (RLOC v1)
//
// Header-only parser & lookup logic so it can be unit-tested on the host
// without PSPSDK headers. Platform file I/O and RenderWare raster patching
// live in src/port/Core/psp/psp_localization.cpp.
// ============================================================================

enum
{
    PSP_LOC_MAGIC            = 0x434F4C52u, // 'RLOC' little-endian
    PSP_LOC_VERSION          = 3u,
    PSP_LOC_LANG_EN          = 0,
    PSP_LOC_LANG_RU          = 1,
    PSP_LOC_FONT_SB_TEX_ID   = 0x6B31F46Fu,
    PSP_LOC_FONT1_SB_TEX_ID  = 0xD4695054u,
    PSP_LOC_FONT_FLAG_SWIZ   = 1u
};

struct PspLocHeader
{
    uint32_t magic;
    uint32_t version;
    uint32_t text_count;       // Russian translated TEXT entries
    uint32_t text_table_off;
    uint32_t en_text_count;    // English PSP-adapted TEXT entries (PS2 -> PSP / Memory Stick)
    uint32_t en_text_table_off;
    uint32_t text_blob_off;
    uint32_t text_blob_size;
    uint32_t font_count;
    uint32_t font_table_off;
    uint32_t crc32;
};

struct PspLocTextEntry
{
    uint32_t asset_id;
    uint32_t scene_id;         // 0 = global fallback; otherwise big-endian 4CC ('HB02', 'GL01', ...)
    uint32_t blob_offset;
    uint32_t asset_size;
};

struct PspLocFontEntry
{
    uint32_t tex_id;
    uint16_t width;
    uint16_t height;
    uint16_t depth;
    uint16_t flags;
    uint32_t clut_off;
    uint32_t pixels_off;
    uint32_t pixels_size;
};

typedef char psp_loc_hdr_sz_ok[sizeof(PspLocHeader) == 44 ? 1 : -1];
typedef char psp_loc_txt_sz_ok[sizeof(PspLocTextEntry) == 16 ? 1 : -1];
typedef char psp_loc_fnt_sz_ok[sizeof(PspLocFontEntry) == 24 ? 1 : -1];

inline uint32_t psp_loc_crc32(const uint8_t* data, size_t len)
{
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i)
    {
        crc ^= (uint32_t)data[i];
        for (int b = 0; b < 8; ++b)
        {
            const uint32_t mask = (uint32_t)(-(int32_t)(crc & 1u));
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return ~crc;
}

struct PspLocBundle
{
    const uint8_t* raw;
    size_t raw_size;
    const PspLocTextEntry* texts;
    uint32_t text_count;
    const PspLocTextEntry* en_texts;
    uint32_t en_text_count;
    const uint8_t* text_blob;
    uint32_t text_blob_size;
    const PspLocFontEntry* fonts;
    uint32_t font_count;

    void reset()
    {
        raw = NULL;
        raw_size = 0u;
        texts = NULL;
        text_count = 0u;
        en_texts = NULL;
        en_text_count = 0u;
        text_blob = NULL;
        text_blob_size = 0u;
        fonts = NULL;
        font_count = 0u;
    }

    static uint64_t make_key(uint32_t asset_id, uint32_t scene_id)
    {
        return ((uint64_t)asset_id << 32) | (uint64_t)scene_id;
    }

    static bool validate_text_table(const uint8_t* data, size_t size, uint32_t table_off,
                                    uint32_t count, uint32_t blob_size)
    {
        const size_t table_bytes = (size_t)count * sizeof(PspLocTextEntry);
        if (table_off < sizeof(PspLocHeader) || (size_t)table_off + table_bytes > size)
            return false;
        const PspLocTextEntry* arr = (const PspLocTextEntry*)(data + table_off);
        for (uint32_t i = 0; i < count; ++i)
        {
            if (i > 0u && make_key(arr[i].asset_id, arr[i].scene_id) <=
                              make_key(arr[i - 1u].asset_id, arr[i - 1u].scene_id))
                return false;
            if ((arr[i].blob_offset & 3u) != 0u) return false;
            if (arr[i].asset_size < 5u) return false;
            if ((size_t)arr[i].blob_offset + (size_t)arr[i].asset_size > (size_t)blob_size)
                return false;
        }
        return true;
    }

    bool parse(const uint8_t* data, size_t size)
    {
        reset();
        if (!data || size < sizeof(PspLocHeader)) return false;

        PspLocHeader hdr;
        memcpy(&hdr, data, sizeof(hdr));
        if (hdr.magic != PSP_LOC_MAGIC || hdr.version != PSP_LOC_VERSION) return false;

        const uint32_t calc_crc = psp_loc_crc32(data + sizeof(PspLocHeader), size - sizeof(PspLocHeader));
        if (calc_crc != hdr.crc32) return false;

        if (hdr.text_blob_off < sizeof(PspLocHeader) ||
            (size_t)hdr.text_blob_off + (size_t)hdr.text_blob_size > size)
            return false;

        if (!validate_text_table(data, size, hdr.text_table_off, hdr.text_count, hdr.text_blob_size))
            return false;
        if (!validate_text_table(data, size, hdr.en_text_table_off, hdr.en_text_count, hdr.text_blob_size))
            return false;

        const size_t font_table_bytes = (size_t)hdr.font_count * sizeof(PspLocFontEntry);
        if (hdr.font_table_off < sizeof(PspLocHeader) ||
            (size_t)hdr.font_table_off + font_table_bytes > size)
            return false;

        const PspLocFontEntry* f_arr = (const PspLocFontEntry*)(data + hdr.font_table_off);
        for (uint32_t i = 0; i < hdr.font_count; ++i)
        {
            if (f_arr[i].depth != 4u || f_arr[i].width == 0u || f_arr[i].height == 0u) return false;
            if ((size_t)f_arr[i].clut_off + 64u > size) return false;
            if ((size_t)f_arr[i].pixels_off + (size_t)f_arr[i].pixels_size > size) return false;
            const size_t expected = ((size_t)f_arr[i].width * (size_t)f_arr[i].height) / 2u;
            if (f_arr[i].pixels_size != expected) return false;
        }

        raw = data;
        raw_size = size;
        texts = (const PspLocTextEntry*)(data + hdr.text_table_off);
        text_count = hdr.text_count;
        en_texts = (const PspLocTextEntry*)(data + hdr.en_text_table_off);
        en_text_count = hdr.en_text_count;
        text_blob = data + hdr.text_blob_off;
        text_blob_size = hdr.text_blob_size;
        fonts = f_arr;
        font_count = hdr.font_count;
        return true;
    }

    const void* find_exact(const PspLocTextEntry* arr, uint32_t count,
                           uint32_t asset_id, uint32_t scene_id, uint32_t* out_size) const
    {
        if (!arr || count == 0u) return NULL;
        const uint64_t target = make_key(asset_id, scene_id);
        uint32_t lo = 0u;
        uint32_t hi = count;
        while (lo < hi)
        {
            const uint32_t mid = lo + ((hi - lo) >> 1);
            const uint64_t cur = make_key(arr[mid].asset_id, arr[mid].scene_id);
            if (cur == target)
            {
                if (out_size) *out_size = arr[mid].asset_size;
                return text_blob + arr[mid].blob_offset;
            }
            if (cur < target) lo = mid + 1u;
            else hi = mid;
        }
        return NULL;
    }

    const void* find_in_table(const PspLocTextEntry* arr, uint32_t count,
                              uint32_t scene_id, uint32_t asset_id, uint32_t* out_size) const
    {
        if (scene_id != 0u)
        {
            const void* exact = find_exact(arr, count, asset_id, scene_id, out_size);
            if (exact) return exact;
        }
        return find_exact(arr, count, asset_id, 0u, out_size);
    }

    const void* find_text(uint32_t scene_id, uint32_t asset_id, uint32_t* out_size) const
    {
        return find_in_table(texts, text_count, scene_id, asset_id, out_size);
    }

    const void* find_en_text(uint32_t scene_id, uint32_t asset_id, uint32_t* out_size) const
    {
        return find_in_table(en_texts, en_text_count, scene_id, asset_id, out_size);
    }

    const PspLocFontEntry* find_font(uint32_t tex_id, const uint8_t** out_clut,
                                     const uint8_t** out_pixels) const
    {
        if (!fonts || font_count == 0u) return NULL;
        for (uint32_t i = 0; i < font_count; ++i)
        {
            if (fonts[i].tex_id == tex_id)
            {
                if (out_clut) *out_clut = raw + fonts[i].clut_off;
                if (out_pixels) *out_pixels = raw + fonts[i].pixels_off;
                return &fonts[i];
            }
        }
        return NULL;
    }
};

// Extra CP1251 characters appended to default_font_assets in xFont.cpp when font override is active.
// Order MUST match tools/build_ru_loc.py (FONT1_EXTRA_CP1251 and FONT_SB_EXTRA_CP1251).
inline size_t psp_loc_font1_extra_charset(uint8_t* out, size_t cap)
{
    static const uint8_t kExtra[37] = {
        0xC0,0xC1,0xC2,0xC3,0xC4,0xC5,0xC6,0xC7,0xC8,0xC9,0xCA,0xCB,0xCC,0xCD,0xCE,0xCF,
        0xD0,0xD1,0xD2,0xD3,0xD4,0xD5,0xD6,0xD7,0xD8,0xD9,0xDA,0xDB,0xDC,0xDD,0xDE,0xDF,
        0xA8,0xAB,0xBB,0xB9,0x97
    };
    if (!out || cap < sizeof(kExtra)) return 0u;
    memcpy(out, kExtra, sizeof(kExtra));
    return sizeof(kExtra);
}

inline size_t psp_loc_font_sb_extra_charset(uint8_t* out, size_t cap)
{
    static const uint8_t kExtra[70] = {
        0xC0,0xC1,0xC2,0xC3,0xC4,0xC5,0xC6,0xC7,0xC8,0xC9,0xCA,0xCB,0xCC,0xCD,0xCE,0xCF,
        0xD0,0xD1,0xD2,0xD3,0xD4,0xD5,0xD6,0xD7,0xD8,0xD9,0xDA,0xDB,0xDC,0xDD,0xDE,0xDF,
        0xE0,0xE1,0xE2,0xE3,0xE4,0xE5,0xE6,0xE7,0xE8,0xE9,0xEA,0xEB,0xEC,0xED,0xEE,0xEF,
        0xF0,0xF1,0xF2,0xF3,0xF4,0xF5,0xF6,0xF7,0xF8,0xF9,0xFA,0xFB,0xFC,0xFD,0xFE,0xFF,
        0xA8,0xB8,0xAB,0xBB,0xB9,0x97
    };
    if (!out || cap < sizeof(kExtra)) return 0u;
    memcpy(out, kExtra, sizeof(kExtra));
    return sizeof(kExtra);
}

inline const char* psp_loc_select_block_word(int count, int is_ru)
{
    if (!is_ru)
    {
        return (count == 1) ? "block" : "blocks";
    }
    int n = count < 0 ? -count : count;
    int m100 = n % 100;
    int m10 = n % 10;
    // "блок" / "блока" / "блоков" in CP1251
    if (m100 >= 11 && m100 <= 14) return "\xE1\xEB\xEE\xEA\xEE\xE2";
    if (m10 == 1) return "\xE1\xEB\xEE\xEA";
    if (m10 >= 2 && m10 <= 4) return "\xE1\xEB\xEE\xEA\xE0";
    return "\xE1\xEB\xEE\xEA\xEE\xE2";
}

#ifdef __cplusplus
extern "C" {
#endif

void psp_loc_init(void);
void psp_loc_try_load_from_dir(const char* dir);
void psp_loc_shutdown(void);
int psp_loc_has_bundle(void);
int psp_loc_is_russian(void);
int psp_loc_get_language(void);
void psp_loc_set_language(int lang);
void* psp_loc_override_text_asset(uint32_t scene_id, uint32_t asset_id, uint32_t* out_size);
int psp_loc_apply_font_texture(uint32_t tex_id, void* rw_texture);
void psp_loc_refresh_scene_text(void);

// Localized hardcoded engine strings (CP1251 when Russian is active, ASCII otherwise).
const char* psp_loc_sys_empty(void);
const char* psp_loc_sys_corrupt_save(void);
const char* psp_loc_sys_mc_access(int state_idx);
const char* psp_loc_sys_a_or_b(void);
const char* psp_loc_sys_block_word(int count);

#ifdef __cplusplus
}
#endif
