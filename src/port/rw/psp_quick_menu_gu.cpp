#include "psp_quick_menu.h"
#include "psp_localization.h"
#include "psp_cache_handoff.h"
#include "rw_psp_internal.h"

extern "C" {
#include "platform.h"
}

#include <pspctrl.h>
#include <pspgu.h>
#include <pspiofilemgr.h>
#include <pspkernel.h>

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

// Verify our header button constants match PSPSDK's <pspctrl.h>.
typedef char psp_qm_btn_check[(PSP_QM_BTN_SELECT == PSP_CTRL_SELECT &&
                               PSP_QM_BTN_START == PSP_CTRL_START &&
                               PSP_QM_BTN_UP == PSP_CTRL_UP &&
                               PSP_QM_BTN_RIGHT == PSP_CTRL_RIGHT &&
                               PSP_QM_BTN_DOWN == PSP_CTRL_DOWN &&
                               PSP_QM_BTN_LEFT == PSP_CTRL_LEFT &&
                               PSP_QM_BTN_LTRIGGER == PSP_CTRL_LTRIGGER &&
                               PSP_QM_BTN_RTRIGGER == PSP_CTRL_RTRIGGER &&
                               PSP_QM_BTN_TRIANGLE == PSP_CTRL_TRIANGLE &&
                               PSP_QM_BTN_CIRCLE == PSP_CTRL_CIRCLE &&
                               PSP_QM_BTN_CROSS == PSP_CTRL_CROSS &&
                               PSP_QM_BTN_SQUARE == PSP_CTRL_SQUARE) ? 1 : -1];

namespace
{
static const char* kCfgPath = "quickmenu.cfg";
static const char* kDrawDistPath = "drawdistance.txt";

static const int kScrW = 480;
static const int kScrH = 272;

// 12-byte 2D untextured color vertex (GU_COLOR_8888 | GU_VERTEX_16BIT | GU_TRANSFORM_2D).
struct UiColorVert
{
    uint32_t color;
    int16_t x, y, z;
    int16_t pad;
};
typedef char ui_color_vert_size_ok[sizeof(UiColorVert) == 12 ? 1 : -1];

// 16-byte 2D textured color vertex (GU_TEXTURE_16BIT | GU_COLOR_8888 | GU_VERTEX_16BIT | GU_TRANSFORM_2D).
struct UiTexVert
{
    int16_t u, v;
    uint32_t color;
    int16_t x, y, z;
    int16_t pad;
};
typedef char ui_tex_vert_size_ok[sizeof(UiTexVert) == 16 ? 1 : -1];

// Double-buffered static vertex scratch (56 KiB total; zero heap allocations, zero display-list bloat).
// Worst-case 10-row open menu uses ~20.5 KiB per frame; 28 KiB leaves ~7.5 KiB headroom.
enum { UI_VBUF_BYTES = 28672 };
static unsigned char __attribute__((aligned(64))) s_ui_vbuf[2][UI_VBUF_BYTES];
static unsigned int s_ui_slot = 0u;
static unsigned int s_ui_used = 0u;

// Compact double-buffered static DDR cache for the FPS overlay (7 KiB total).
// Rebuilt and published only when PspOverlayCacheKey changes (~once per 150 ms),
// then rendered in 2 batched sceGuDrawArray calls (background triangles + font sprites)
// with zero per-frame D-cache writebacks or snprintf("%f") on steady frames.
enum
{
    OV_MAX_BG_VERTS  = 128, // 4 rounded rects * 5 sub-rects * 6 verts = 120
    OV_MAX_TXT_VERTS = 128  // up to 64 visible glyphs (DETAILED peak ~58 glyphs = 116 verts)
};
struct __attribute__((aligned(64))) OverlayCacheSlot
{
    UiColorVert bg[OV_MAX_BG_VERTS];   // 1536 B (24 cache lines)
    UiTexVert   txt[OV_MAX_TXT_VERTS]; // 2048 B (32 cache lines)
};
typedef char ov_bg_align_ok[(sizeof(UiColorVert) * OV_MAX_BG_VERTS) % 64 == 0 ? 1 : -1];
typedef char ov_txt_align_ok[(sizeof(UiTexVert) * OV_MAX_TXT_VERTS) % 64 == 0 ? 1 : -1];
static OverlayCacheSlot s_ov_slots[2];
static unsigned int s_ov_slot = 0u;
static bool s_ov_valid = false;
static PspOverlayCacheKey s_ov_key;
static unsigned int s_ov_bg_count = 0u;
static unsigned int s_ov_txt_count = 0u;
static const UiColorVert* s_ov_bg_ptr = NULL;
static const UiTexVert* s_ov_txt_ptr = NULL;

// Static font atlas (128x64 T4 = 4 KiB) + 16-entry CLUT (64 B) + decorative sprites (32x16 4444 = 1 KiB).
static unsigned char __attribute__((aligned(64))) s_font_atlas[(128 * 64) / 2];
static uint32_t __attribute__((aligned(64))) s_font_clut[16];
static uint16_t __attribute__((aligned(64))) s_deco_atlas[32 * 16];
static bool s_assets_ready = false;

static PspQuickMenuState s_qm;
static bool s_qm_initialized = false;

inline uint32_t ui_rgba(unsigned r, unsigned g, unsigned b, unsigned a)
{
    return ((a & 0xFFu) << 24) | ((b & 0xFFu) << 16) | ((g & 0xFFu) << 8) | (r & 0xFFu);
}

inline uint16_t ui_rgba4444(unsigned r, unsigned g, unsigned b, unsigned a)
{
    return (uint16_t)(((a >> 4) << 12) | ((b >> 4) << 8) | ((g >> 4) << 4) | (r >> 4));
}

static void* ui_alloc_verts(unsigned int bytes)
{
    unsigned int aligned = (s_ui_used + 3u) & ~3u;
    if (aligned + bytes > UI_VBUF_BYTES) return NULL;
    void* ptr = &s_ui_vbuf[s_ui_slot][aligned];
    s_ui_used = aligned + bytes;
    return ptr;
}

// Clean semi-bold 8x8 ASCII bitmap font (0x20..0x7E, MSB = leftmost pixel, 1px right/bottom spacing).
static const unsigned char kFont8x8[95][8] = {
    { 0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00 }, // ' '
    { 0x18,0x3C,0x3C,0x18,0x18,0x00,0x18,0x00 }, // '!'
    { 0x6C,0x6C,0x24,0x00,0x00,0x00,0x00,0x00 }, // '"'
    { 0x36,0x7F,0x36,0x36,0x7F,0x36,0x00,0x00 }, // '#'
    { 0x18,0x3E,0x60,0x3C,0x06,0x7C,0x18,0x00 }, // '$'
    { 0x62,0x64,0x08,0x10,0x26,0x46,0x00,0x00 }, // '%'
    { 0x38,0x6C,0x38,0x76,0xDC,0xCC,0x76,0x00 }, // '&'
    { 0x18,0x18,0x30,0x00,0x00,0x00,0x00,0x00 }, // '''
    { 0x0C,0x18,0x30,0x30,0x30,0x18,0x0C,0x00 }, // '('
    { 0x30,0x18,0x0C,0x0C,0x0C,0x18,0x30,0x00 }, // ')'
    { 0x00,0x66,0x3C,0xFF,0x3C,0x66,0x00,0x00 }, // '*'
    { 0x00,0x18,0x18,0x7E,0x18,0x18,0x00,0x00 }, // '+'
    { 0x00,0x00,0x00,0x00,0x00,0x18,0x18,0x30 }, // ','
    { 0x00,0x00,0x00,0x7E,0x00,0x00,0x00,0x00 }, // '-'
    { 0x00,0x00,0x00,0x00,0x00,0x18,0x18,0x00 }, // '.'
    { 0x02,0x06,0x0C,0x18,0x30,0x60,0x40,0x00 }, // '/'
    { 0x3C,0x66,0x6E,0x76,0x66,0x66,0x3C,0x00 }, // '0'
    { 0x18,0x38,0x18,0x18,0x18,0x18,0x7E,0x00 }, // '1'
    { 0x3C,0x66,0x06,0x1C,0x30,0x60,0x7E,0x00 }, // '2'
    { 0x3C,0x66,0x06,0x1C,0x06,0x66,0x3C,0x00 }, // '3'
    { 0x0C,0x1C,0x3C,0x6C,0x7E,0x0C,0x0C,0x00 }, // '4'
    { 0x7E,0x60,0x7C,0x06,0x06,0x66,0x3C,0x00 }, // '5'
    { 0x3C,0x60,0x7C,0x66,0x66,0x66,0x3C,0x00 }, // '6'
    { 0x7E,0x66,0x0C,0x18,0x18,0x18,0x18,0x00 }, // '7'
    { 0x3C,0x66,0x66,0x3C,0x66,0x66,0x3C,0x00 }, // '8'
    { 0x3C,0x66,0x66,0x3E,0x06,0x0C,0x38,0x00 }, // '9'
    { 0x00,0x18,0x18,0x00,0x18,0x18,0x00,0x00 }, // ':'
    { 0x00,0x18,0x18,0x00,0x18,0x18,0x30,0x00 }, // ';'
    { 0x06,0x1C,0x38,0x70,0x38,0x1C,0x06,0x00 }, // '<'
    { 0x00,0x00,0x7E,0x00,0x7E,0x00,0x00,0x00 }, // '='
    { 0x60,0x38,0x1C,0x0E,0x1C,0x38,0x60,0x00 }, // '>'
    { 0x3C,0x66,0x0C,0x18,0x18,0x00,0x18,0x00 }, // '?'
    { 0x3C,0x66,0x6E,0x6E,0x60,0x62,0x3C,0x00 }, // '@'
    { 0x18,0x3C,0x66,0x66,0x7E,0x66,0x66,0x00 }, // 'A'
    { 0x7C,0x66,0x66,0x7C,0x66,0x66,0x7C,0x00 }, // 'B'
    { 0x3C,0x66,0x60,0x60,0x60,0x66,0x3C,0x00 }, // 'C'
    { 0x78,0x6C,0x66,0x66,0x66,0x6C,0x78,0x00 }, // 'D'
    { 0x7E,0x60,0x60,0x7C,0x60,0x60,0x7E,0x00 }, // 'E'
    { 0x7E,0x60,0x60,0x7C,0x60,0x60,0x60,0x00 }, // 'F'
    { 0x3C,0x66,0x60,0x6E,0x66,0x66,0x3E,0x00 }, // 'G'
    { 0x66,0x66,0x66,0x7E,0x66,0x66,0x66,0x00 }, // 'H'
    { 0x3C,0x18,0x18,0x18,0x18,0x18,0x3C,0x00 }, // 'I'
    { 0x1E,0x0C,0x0C,0x0C,0x6C,0x6C,0x38,0x00 }, // 'J'
    { 0x66,0x6C,0x78,0x70,0x78,0x6C,0x66,0x00 }, // 'K'
    { 0x60,0x60,0x60,0x60,0x60,0x60,0x7E,0x00 }, // 'L'
    { 0x63,0x77,0x7F,0x6B,0x63,0x63,0x63,0x00 }, // 'M'
    { 0x66,0x76,0x7E,0x7E,0x6E,0x66,0x66,0x00 }, // 'N'
    { 0x3C,0x66,0x66,0x66,0x66,0x66,0x3C,0x00 }, // 'O'
    { 0x7C,0x66,0x66,0x7C,0x60,0x60,0x60,0x00 }, // 'P'
    { 0x3C,0x66,0x66,0x66,0x6A,0x6C,0x36,0x00 }, // 'Q'
    { 0x7C,0x66,0x66,0x7C,0x6C,0x66,0x66,0x00 }, // 'R'
    { 0x3C,0x66,0x60,0x3C,0x06,0x66,0x3C,0x00 }, // 'S'
    { 0x7E,0x18,0x18,0x18,0x18,0x18,0x18,0x00 }, // 'T'
    { 0x66,0x66,0x66,0x66,0x66,0x66,0x3C,0x00 }, // 'U'
    { 0x66,0x66,0x66,0x66,0x66,0x3C,0x18,0x00 }, // 'V'
    { 0x63,0x63,0x63,0x6B,0x7F,0x77,0x63,0x00 }, // 'W'
    { 0x66,0x66,0x3C,0x18,0x3C,0x66,0x66,0x00 }, // 'X'
    { 0x66,0x66,0x66,0x3C,0x18,0x18,0x18,0x00 }, // 'Y'
    { 0x7E,0x06,0x0C,0x18,0x30,0x60,0x7E,0x00 }, // 'Z'
    { 0x3C,0x30,0x30,0x30,0x30,0x30,0x3C,0x00 }, // '['
    { 0x40,0x60,0x30,0x18,0x0C,0x06,0x02,0x00 }, // '\'
    { 0x3C,0x0C,0x0C,0x0C,0x0C,0x0C,0x3C,0x00 }, // ']'
    { 0x18,0x3C,0x66,0x00,0x00,0x00,0x00,0x00 }, // '^'
    { 0x00,0x00,0x00,0x00,0x00,0x00,0x7E,0x00 }, // '_'
    { 0x30,0x18,0x0C,0x00,0x00,0x00,0x00,0x00 }, // '`'
    { 0x00,0x00,0x3C,0x06,0x3E,0x66,0x3E,0x00 }, // 'a'
    { 0x60,0x60,0x7C,0x66,0x66,0x66,0x7C,0x00 }, // 'b'
    { 0x00,0x00,0x3C,0x66,0x60,0x66,0x3C,0x00 }, // 'c'
    { 0x06,0x06,0x3E,0x66,0x66,0x66,0x3E,0x00 }, // 'd'
    { 0x00,0x00,0x3C,0x66,0x7E,0x60,0x3C,0x00 }, // 'e'
    { 0x1C,0x30,0x7C,0x30,0x30,0x30,0x30,0x00 }, // 'f'
    { 0x00,0x00,0x3E,0x66,0x66,0x3E,0x06,0x3C }, // 'g'
    { 0x60,0x60,0x7C,0x66,0x66,0x66,0x66,0x00 }, // 'h'
    { 0x18,0x00,0x38,0x18,0x18,0x18,0x3C,0x00 }, // 'i'
    { 0x0C,0x00,0x1C,0x0C,0x0C,0x6C,0x38,0x00 }, // 'j'
    { 0x60,0x60,0x66,0x6C,0x78,0x6C,0x66,0x00 }, // 'k'
    { 0x38,0x18,0x18,0x18,0x18,0x18,0x3C,0x00 }, // 'l'
    { 0x00,0x00,0x76,0x7F,0x6B,0x6B,0x63,0x00 }, // 'm'
    { 0x00,0x00,0x7C,0x66,0x66,0x66,0x66,0x00 }, // 'n'
    { 0x00,0x00,0x3C,0x66,0x66,0x66,0x3C,0x00 }, // 'o'
    { 0x00,0x00,0x7C,0x66,0x66,0x7C,0x60,0x60 }, // 'p'
    { 0x00,0x00,0x3E,0x66,0x66,0x3E,0x06,0x06 }, // 'q'
    { 0x00,0x00,0x5C,0x66,0x60,0x60,0x60,0x00 }, // 'r'
    { 0x00,0x00,0x3E,0x60,0x3C,0x06,0x7C,0x00 }, // 's'
    { 0x30,0x30,0x7C,0x30,0x30,0x36,0x1C,0x00 }, // 't'
    { 0x00,0x00,0x66,0x66,0x66,0x66,0x3E,0x00 }, // 'u'
    { 0x00,0x00,0x66,0x66,0x66,0x3C,0x18,0x00 }, // 'v'
    { 0x00,0x00,0x63,0x6B,0x6B,0x7F,0x36,0x00 }, // 'w'
    { 0x00,0x00,0x66,0x3C,0x18,0x3C,0x66,0x00 }, // 'x'
    { 0x00,0x00,0x66,0x66,0x66,0x3E,0x06,0x3C }, // 'y'
    { 0x00,0x00,0x7E,0x0C,0x18,0x30,0x7E,0x00 }, // 'z'
    { 0x0E,0x18,0x18,0x70,0x18,0x18,0x0E,0x00 }, // '{'
    { 0x18,0x18,0x18,0x00,0x18,0x18,0x18,0x00 }, // '|'
    { 0x70,0x18,0x18,0x0E,0x18,0x18,0x70,0x00 }, // '}'
    { 0x36,0x6C,0x00,0x00,0x00,0x00,0x00,0x00 }  // '~'
};

static void build_ui_assets()
{
    if (s_assets_ready) return;
    s_assets_ready = true;

    // 1. Font T4 atlas (128x64, 16x6 grid of 8x8 glyphs).
    memset(s_font_atlas, 0, sizeof(s_font_atlas));
    for (int i = 0; i < 16; ++i) s_font_clut[i] = 0x00FFFFFFu;
    s_font_clut[15] = 0xFFFFFFFFu;

    for (int ch = 0; ch < 95; ++ch)
    {
        const int gx = (ch & 15) * 8;
        const int gy = (ch >> 4) * 8;
        for (int row = 0; row < 8; ++row)
        {
            const unsigned char bits = kFont8x8[ch][row];
            const int py = gy + row;
            for (int col = 0; col < 8; ++col)
            {
                if (bits & (0x80u >> col))
                {
                    const int px = gx + col;
                    const int byte_idx = (py * 128 + px) >> 1;
                    if (px & 1) s_font_atlas[byte_idx] |= 0xF0u;
                    else        s_font_atlas[byte_idx] |= 0x0Fu;
                }
            }
        }
    }

    // 2. Decorative sprites (32x16 RGBA4444):
    //    Left  16x16 (u=0..15):  glossy Bikini Bottom bubble
    //    Right 16x16 (u=16..31): iconic 5-petal Bikini Bottom sky flower
    memset(s_deco_atlas, 0, sizeof(s_deco_atlas));
    for (int y = 0; y < 16; ++y)
    {
        for (int x = 0; x < 16; ++x)
        {
            const float dx = (float)x - 7.5f;
            const float dy = (float)y - 7.5f;
            const float r = sqrtf(dx * dx + dy * dy);

            // Bubble (u=0..15)
            if (r <= 7.4f)
            {
                float a = 0.0f;
                float cr = 165.0f, cg = 232.0f, cb = 255.0f;
                if (r >= 5.2f)
                {
                    float rim = 1.0f - fabsf(r - 6.3f) / 1.25f;
                    if (rim < 0.0f) rim = 0.0f;
                    a = 70.0f + 185.0f * rim;
                    cr = 205.0f + 50.0f * rim;
                    cg = 242.0f + 13.0f * rim;
                    cb = 255.0f;
                }
                else
                {
                    a = 42.0f + 38.0f * (r / 5.2f);
                }

                // Glossy top-left highlight
                const float hx = (float)x - 5.0f;
                const float hy = (float)y - 4.7f;
                const float hr = sqrtf(hx * hx * 1.15f + hy * hy * 1.35f);
                if (hr < 2.6f)
                {
                    const float h = 1.0f - (hr / 2.6f);
                    cr = cr + (255.0f - cr) * h;
                    cg = cg + (255.0f - cg) * h;
                    cb = 255.0f;
                    a = a + (255.0f - a) * h;
                }

                // Subtle bottom-right bounce glint
                const float gx2 = (float)x - 10.3f;
                const float gy2 = (float)y - 10.5f;
                const float gr = sqrtf(gx2 * gx2 + gy2 * gy2);
                if (gr < 1.9f)
                {
                    const float g2 = (1.0f - gr / 1.9f) * 0.65f;
                    cr = cr + (255.0f - cr) * g2;
                    cg = cg + (255.0f - cg) * g2;
                    a = a + (230.0f - a) * g2;
                }

                if (a > 255.0f) a = 255.0f;
                s_deco_atlas[y * 32 + x] = ui_rgba4444((unsigned)cr, (unsigned)cg, (unsigned)cb, (unsigned)a);
            }

            // 5-petal Bikini Bottom sky flower (u=16..31)
            const float ang = atan2f(dy, dx);
            const float petal = 4.6f + 2.35f * cosf(5.0f * ang - 0.35f);
            if (r <= petal + 0.6f)
            {
                float alpha = 235.0f;
                if (r > petal - 0.4f)
                {
                    alpha = 235.0f * (1.0f - (r - (petal - 0.4f)));
                    if (alpha < 0.0f) alpha = 0.0f;
                }
                // Hollow translucent center ring characteristic of BFBB sky flowers.
                if (r < 2.2f)
                {
                    float hole = (r < 1.2f) ? 0.18f : (0.18f + 0.82f * (r - 1.2f));
                    alpha *= hole;
                }
                const unsigned bright = (r > 2.6f && r < petal - 0.6f) ? 255u : 225u;
                s_deco_atlas[y * 32 + 16 + x] = ui_rgba4444(bright, bright, bright, (unsigned)alpha);
            }
        }
    }

    sceKernelDcacheWritebackRange(s_font_atlas, sizeof(s_font_atlas));
    sceKernelDcacheWritebackRange(s_font_clut, sizeof(s_font_clut));
    sceKernelDcacheWritebackRange(s_deco_atlas, sizeof(s_deco_atlas));
}

// ============================================================================
// Safe Memory Stick file helpers (never write during suspend; serialize MS I/O)
// ============================================================================
static bool write_text_file_safe(const char* path, const char* text)
{
    if (!path || !text) return false;
    if (platform_power_suspended()) return false;
    const size_t len = strlen(text);
    platform_ms_io_lock();
    SceUID fd = sceIoOpen(path, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC, 0777);
    bool ok = false;
    if (fd >= 0)
    {
        int written = sceIoWrite(fd, text, (int)len);
        sceIoClose(fd);
        ok = (written == (int)len);
    }
    platform_ms_io_unlock();
    return ok;
}

static bool read_text_file_safe(const char* path, char* out, size_t cap)
{
    if (!path || !out || cap < 2u) return false;
    out[0] = '\0';
    if (platform_power_suspended()) return false;
    platform_ms_io_lock();
    SceUID fd = sceIoOpen(path, PSP_O_RDONLY, 0);
    bool ok = false;
    if (fd >= 0)
    {
        int n = sceIoRead(fd, out, (int)(cap - 1u));
        sceIoClose(fd);
        if (n >= 0)
        {
            out[n] = '\0';
            ok = true;
        }
    }
    platform_ms_io_unlock();
    return ok;
}

// ============================================================================
// GU 2D drawing primitives (batching-friendly, zero heap allocations)
// ============================================================================
static bool s_ui_tex_bound_font = false;
static bool s_ui_tex_bound_deco = false;

static void ui_disable_tex()
{
    if (s_ui_tex_bound_font || s_ui_tex_bound_deco)
    {
        sceGuDisable(GU_TEXTURE_2D);
        s_ui_tex_bound_font = false;
        s_ui_tex_bound_deco = false;
    }
}

static void ui_bind_font()
{
    if (s_ui_tex_bound_font) return;
    sceGuEnable(GU_TEXTURE_2D);
    sceGuTexMode(GU_PSM_T4, 0, 0, GU_FALSE);
    sceGuClutMode(GU_PSM_8888, 0, 0x0F, 0);
    sceGuClutLoad(2, s_font_clut);
    sceGuTexImage(0, 128, 64, 128, s_font_atlas);
    sceGuTexFunc(GU_TFX_MODULATE, GU_TCC_RGBA);
    sceGuTexFilter(GU_NEAREST, GU_NEAREST);
    sceGuTexWrap(GU_CLAMP, GU_CLAMP);
    sceGuTexScale(1.0f, 1.0f);
    sceGuTexOffset(0.0f, 0.0f);
    sceGuTexFlush();
    s_ui_tex_bound_font = true;
    s_ui_tex_bound_deco = false;
}

static void ui_bind_deco()
{
    if (s_ui_tex_bound_deco) return;
    sceGuEnable(GU_TEXTURE_2D);
    sceGuTexMode(GU_PSM_4444, 0, 0, GU_FALSE);
    sceGuTexImage(0, 32, 16, 32, s_deco_atlas);
    sceGuTexFunc(GU_TFX_MODULATE, GU_TCC_RGBA);
    sceGuTexFilter(GU_LINEAR, GU_LINEAR);
    sceGuTexWrap(GU_CLAMP, GU_CLAMP);
    sceGuTexScale(1.0f, 1.0f);
    sceGuTexOffset(0.0f, 0.0f);
    sceGuTexFlush();
    s_ui_tex_bound_deco = true;
    s_ui_tex_bound_font = false;
}

static void ui_rect_solid(int x, int y, int w, int h, uint32_t col)
{
    if (w <= 0 || h <= 0) return;
    UiColorVert* v = (UiColorVert*)ui_alloc_verts(2u * sizeof(UiColorVert));
    if (!v) return;
    v[0].color = col; v[0].x = (int16_t)x;       v[0].y = (int16_t)y;       v[0].z = 0; v[0].pad = 0;
    v[1].color = col; v[1].x = (int16_t)(x + w); v[1].y = (int16_t)(y + h); v[1].z = 0; v[1].pad = 0;
    ui_disable_tex();
    sceGuDrawArray(GU_SPRITES, GU_COLOR_8888 | GU_VERTEX_16BIT | GU_TRANSFORM_2D,
                   2, NULL, psp_cache::publish(v, 2u).data());
}

static void ui_rect_vgrad(int x, int y, int w, int h, uint32_t top_col, uint32_t bot_col)
{
    if (w <= 0 || h <= 0) return;
    UiColorVert* v = (UiColorVert*)ui_alloc_verts(4u * sizeof(UiColorVert));
    if (!v) return;
    v[0].color = top_col; v[0].x = (int16_t)x;       v[0].y = (int16_t)y;       v[0].z = 0; v[0].pad = 0;
    v[1].color = top_col; v[1].x = (int16_t)(x + w); v[1].y = (int16_t)y;       v[1].z = 0; v[1].pad = 0;
    v[2].color = bot_col; v[2].x = (int16_t)x;       v[2].y = (int16_t)(y + h); v[2].z = 0; v[2].pad = 0;
    v[3].color = bot_col; v[3].x = (int16_t)(x + w); v[3].y = (int16_t)(y + h); v[3].z = 0; v[3].pad = 0;
    ui_disable_tex();
    sceGuDrawArray(GU_TRIANGLE_STRIP, GU_COLOR_8888 | GU_VERTEX_16BIT | GU_TRANSFORM_2D,
                   4, NULL, psp_cache::publish(v, 4u).data());
}

// Rounded rectangle (2px chamfered corners) with vertical gradient fill.
static void ui_round_rect_vgrad(int x, int y, int w, int h, uint32_t top_col, uint32_t bot_col)
{
    if (w < 6 || h < 6)
    {
        ui_rect_vgrad(x, y, w, h, top_col, bot_col);
        return;
    }
    ui_rect_solid(x + 2, y, w - 4, 1, top_col);
    ui_rect_solid(x + 1, y + 1, w - 2, 1, top_col);
    ui_rect_vgrad(x, y + 2, w, h - 4, top_col, bot_col);
    ui_rect_solid(x + 1, y + h - 2, w - 2, 1, bot_col);
    ui_rect_solid(x + 2, y + h - 1, w - 4, 1, bot_col);
}

static void ui_rect_outline(int x, int y, int w, int h, int t, uint32_t top_col, uint32_t bot_col)
{
    if (w <= 0 || h <= 0 || t <= 0) return;
    ui_rect_solid(x, y, w, t, top_col);
    ui_rect_solid(x, y + h - t, w, t, bot_col);
    ui_rect_vgrad(x, y + t, t, h - 2 * t, top_col, bot_col);
    ui_rect_vgrad(x + w - t, y + t, t, h - 2 * t, top_col, bot_col);
}

static void ui_draw_deco(int u0, int x, int y, int size, uint32_t col)
{
    UiTexVert* v = (UiTexVert*)ui_alloc_verts(2u * sizeof(UiTexVert));
    if (!v) return;
    v[0].u = (int16_t)u0;        v[0].v = 0;  v[0].color = col; v[0].x = (int16_t)x;          v[0].y = (int16_t)y;          v[0].z = 0; v[0].pad = 0;
    v[1].u = (int16_t)(u0 + 16); v[1].v = 16; v[1].color = col; v[1].x = (int16_t)(x + size); v[1].y = (int16_t)(y + size); v[1].z = 0; v[1].pad = 0;
    ui_bind_deco();
    sceGuDrawArray(GU_SPRITES, GU_TEXTURE_16BIT | GU_COLOR_8888 | GU_VERTEX_16BIT | GU_TRANSFORM_2D,
                   2, NULL, psp_cache::publish(v, 2u).data());
}

static void ui_draw_text_pass(int x, int y, const char* s, uint32_t col, int scale, int adv)
{
    if (!s || !s[0]) return;
    unsigned int visible = 0u;
    for (const char* p = s; *p && visible < 96u; ++p)
    {
        if (*p != ' ') ++visible;
    }
    if (visible == 0u) return;

    UiTexVert* v = (UiTexVert*)ui_alloc_verts(visible * 2u * sizeof(UiTexVert));
    if (!v) return;

    const int gw = 8 * scale;
    const int gh = 8 * scale;
    const int step = adv * scale;
    unsigned int n = 0u;
    int cx = x;

    for (const char* p = s; *p && n < visible * 2u; ++p)
    {
        unsigned char c = (unsigned char)*p;
        if (c == ' ')
        {
            cx += step;
            continue;
        }
        if (c < 32u || c > 126u) c = '?';
        const int idx = (int)c - 32;
        const int16_t u0 = (int16_t)((idx & 15) * 8);
        const int16_t v0 = (int16_t)((idx >> 4) * 8);
        v[n].u = u0;     v[n].v = v0;     v[n].color = col; v[n].x = (int16_t)cx;        v[n].y = (int16_t)y;        v[n].z = 0; v[n].pad = 0;
        ++n;
        v[n].u = u0 + 8; v[n].v = v0 + 8; v[n].color = col; v[n].x = (int16_t)(cx + gw); v[n].y = (int16_t)(y + gh); v[n].z = 0; v[n].pad = 0;
        ++n;
        cx += step;
    }
    if (n > 0u)
    {
        ui_bind_font();
        sceGuDrawArray(GU_SPRITES, GU_TEXTURE_16BIT | GU_COLOR_8888 | GU_VERTEX_16BIT | GU_TRANSFORM_2D,
                       (int)n, NULL, psp_cache::publish(v, (size_t)n).data());
    }
}

static void ui_text(int x, int y, const char* s, uint32_t col, int scale = 1, int adv = 8)
{
    const uint32_t shadow = ui_rgba(3, 14, 30, 225);
    ui_draw_text_pass(x + scale, y + scale, s, shadow, scale, adv);
    ui_draw_text_pass(x, y, s, col, scale, adv);
}

static void ui_text_centered(int x0, int w, int y, const char* s, uint32_t col, int scale = 1, int adv = 8)
{
    if (!s) return;
    const int len = (int)strlen(s);
    const int tw = len * adv * scale;
    ui_text(x0 + (w - tw) / 2, y, s, col, scale, adv);
}

// ============================================================================
// Bikini Bottom FPS & Frame-Time Overlay (cached static DDR vertex batch)
// ============================================================================
static void ov_push_rect_vgrad(UiColorVert* dst, unsigned int& n,
                               int x, int y, int w, int h,
                               uint32_t top_col, uint32_t bot_col)
{
    if (w <= 0 || h <= 0 || n + 6u > OV_MAX_BG_VERTS) return;
    const int16_t x0 = (int16_t)x;
    const int16_t y0 = (int16_t)y;
    const int16_t x1 = (int16_t)(x + w);
    const int16_t y1 = (int16_t)(y + h);
    dst[n].color = top_col; dst[n].x = x0; dst[n].y = y0; dst[n].z = 0; dst[n].pad = 0; ++n;
    dst[n].color = top_col; dst[n].x = x1; dst[n].y = y0; dst[n].z = 0; dst[n].pad = 0; ++n;
    dst[n].color = bot_col; dst[n].x = x0; dst[n].y = y1; dst[n].z = 0; dst[n].pad = 0; ++n;
    dst[n].color = top_col; dst[n].x = x1; dst[n].y = y0; dst[n].z = 0; dst[n].pad = 0; ++n;
    dst[n].color = bot_col; dst[n].x = x1; dst[n].y = y1; dst[n].z = 0; dst[n].pad = 0; ++n;
    dst[n].color = bot_col; dst[n].x = x0; dst[n].y = y1; dst[n].z = 0; dst[n].pad = 0; ++n;
}

static void ov_push_round_rect_vgrad(UiColorVert* dst, unsigned int& n,
                                     int x, int y, int w, int h,
                                     uint32_t top_col, uint32_t bot_col)
{
    if (w < 6 || h < 6)
    {
        ov_push_rect_vgrad(dst, n, x, y, w, h, top_col, bot_col);
        return;
    }
    ov_push_rect_vgrad(dst, n, x + 2, y,         w - 4, 1,     top_col, top_col);
    ov_push_rect_vgrad(dst, n, x + 1, y + 1,     w - 2, 1,     top_col, top_col);
    ov_push_rect_vgrad(dst, n, x,     y + 2,     w,     h - 4, top_col, bot_col);
    ov_push_rect_vgrad(dst, n, x + 1, y + h - 2, w - 2, 1,     bot_col, bot_col);
    ov_push_rect_vgrad(dst, n, x + 2, y + h - 1, w - 4, 1,     bot_col, bot_col);
}

static void ov_push_text_pass(UiTexVert* dst, unsigned int& n,
                              int x, int y, const char* s, uint32_t col, int adv)
{
    if (!s) return;
    int cx = x;
    for (const char* p = s; *p; ++p)
    {
        unsigned char c = (unsigned char)*p;
        if (c == ' ')
        {
            cx += adv;
            continue;
        }
        if (n + 2u > OV_MAX_TXT_VERTS) break;
        if (c < 32u || c > 126u) c = '?';
        const int idx = (int)c - 32;
        const int16_t u0 = (int16_t)((idx & 15) * 8);
        const int16_t v0 = (int16_t)((idx >> 4) * 8);
        dst[n].u = u0;     dst[n].v = v0;     dst[n].color = col;
        dst[n].x = (int16_t)cx;       dst[n].y = (int16_t)y;       dst[n].z = 0; dst[n].pad = 0;
        ++n;
        dst[n].u = u0 + 8; dst[n].v = v0 + 8; dst[n].color = col;
        dst[n].x = (int16_t)(cx + 8); dst[n].y = (int16_t)(y + 8); dst[n].z = 0; dst[n].pad = 0;
        ++n;
        cx += adv;
    }
}

static void ov_push_text(UiTexVert* dst, unsigned int& n,
                         int x, int y, const char* s, uint32_t col, int adv)
{
    const uint32_t shadow = ui_rgba(3, 14, 30, 225);
    ov_push_text_pass(dst, n, x + 1, y + 1, s, shadow, adv);
    ov_push_text_pass(dst, n, x,     y,     s, col,    adv);
}

static void rebuild_fps_overlay_cache(const PspOverlayCacheKey& key)
{
    s_ov_slot ^= 1u;
    OverlayCacheSlot& slot = s_ov_slots[s_ov_slot];
    unsigned int bg_n = 0u;
    unsigned int txt_n = 0u;

    const bool detailed = (key.mode == PSP_OVERLAY_DETAILED);
    const int pad_x = 7;
    const int box_w = detailed ? 160 : 138;
    const int box_h = detailed ? 30 : 18;
    int x = 6;
    int y = 6;

    switch (key.corner)
    {
    case PSP_CORNER_TOP_RIGHT:
        x = kScrW - box_w - 6;
        y = 6;
        break;
    case PSP_CORNER_BOT_LEFT:
        x = 6;
        y = kScrH - box_h - 6;
        break;
    case PSP_CORNER_BOT_RIGHT:
        x = kScrW - box_w - 6;
        y = kScrH - box_h - 6;
        break;
    default:
        break;
    }

    // Subtle cartoon drop shadow + ocean glass plate + gold/aqua rim (1 batched GU_TRIANGLES draw).
    ov_push_round_rect_vgrad(slot.bg, bg_n, x + 2, y + 2, box_w,     box_h,     ui_rgba(2, 10, 22, 120),   ui_rgba(2, 10, 22, 120));
    ov_push_round_rect_vgrad(slot.bg, bg_n, x,     y,     box_w,     box_h,     ui_rgba(5, 22, 46, 235),   ui_rgba(3, 14, 30, 235));
    ov_push_round_rect_vgrad(slot.bg, bg_n, x + 1, y + 1, box_w - 2, box_h - 2, ui_rgba(255, 214, 56, 215), ui_rgba(68, 198, 245, 200));
    ov_push_round_rect_vgrad(slot.bg, bg_n, x + 2, y + 2, box_w - 4, box_h - 4, ui_rgba(12, 74, 126, 215), ui_rgba(5, 32, 66, 228));

    uint32_t fps_col;
    if (key.fps_tenths >= 275)      fps_col = ui_rgba(98, 255, 134, 255);  // Bikini kelp green
    else if (key.fps_tenths >= 220) fps_col = ui_rgba(255, 228, 72, 255);  // SpongeBob yellow
    else                            fps_col = ui_rgba(255, 104, 104, 255); // Patrick coral red

    char fps_str[16];
    char ms_str[16];
    psp_qm_format_tenths_fixed(fps_str, sizeof(fps_str), key.fps_tenths, 4, " FPS");
    psp_qm_format_tenths_fixed(ms_str, sizeof(ms_str), key.ms_tenths, 5, "ms");

    const int ty = y + (detailed ? 4 : 5);
    ov_push_text(slot.txt, txt_n, x + pad_x,      ty, fps_str, fps_col, 8);
    ov_push_text(slot.txt, txt_n, x + pad_x + 70, ty, ms_str,  ui_rgba(234, 249, 255, 255), 8);

    if (detailed)
    {
        char line2[32];
        psp_qm_format_overlay_line2(line2, sizeof(line2), key.cpu_tenths, key.dd_code);
        ov_push_text(slot.txt, txt_n, x + pad_x, y + 17, line2, ui_rgba(148, 228, 255, 255), 7);
    }

    s_ov_bg_count = bg_n;
    s_ov_txt_count = txt_n;
    s_ov_bg_ptr = (bg_n > 0u) ? psp_cache::publish(slot.bg, (size_t)bg_n).data() : NULL;
    s_ov_txt_ptr = (txt_n > 0u) ? psp_cache::publish(slot.txt, (size_t)txt_n).data() : NULL;
    s_ov_key = key;
    s_ov_valid = true;
}

static void draw_fps_overlay()
{
    if (s_qm.overlay_mode == PSP_OVERLAY_OFF) return;

    const PspOverlayCacheKey key = psp_qm_make_overlay_key(s_qm);
    if (!s_ov_valid || key != s_ov_key)
    {
        rebuild_fps_overlay_cache(key);
    }

    if (s_ov_bg_count > 0u && s_ov_bg_ptr)
    {
        ui_disable_tex();
        sceGuDrawArray(GU_TRIANGLES, GU_COLOR_8888 | GU_VERTEX_16BIT | GU_TRANSFORM_2D,
                       (int)s_ov_bg_count, NULL, s_ov_bg_ptr);
    }
    if (s_ov_txt_count > 0u && s_ov_txt_ptr)
    {
        ui_bind_font();
        sceGuDrawArray(GU_SPRITES, GU_TEXTURE_16BIT | GU_COLOR_8888 | GU_VERTEX_16BIT | GU_TRANSFORM_2D,
                       (int)s_ov_txt_count, NULL, s_ov_txt_ptr);
    }
}

// ============================================================================
// Bikini Bottom Quick Menu (480x272)
// ============================================================================
static void draw_quick_menu()
{
    if (!s_qm.open) return;

    const int x0 = 54;
    const int y0 = 5;
    const int w = 372;
    const int h = 262;

    const float t_sec = (float)((s_qm.anim_us - s_qm.opened_at_us) & 0x3FFFFFFFULL) * 0.000001f;

    // 1. Soft floating shadow + cartoon dark outline + SpongeBob golden frame + ocean panel.
    ui_round_rect_vgrad(x0 + 5, y0 + 5, w, h, ui_rgba(2, 10, 22, 128), ui_rgba(2, 10, 22, 128));
    ui_round_rect_vgrad(x0, y0, w, h, ui_rgba(4, 18, 36, 248), ui_rgba(2, 12, 26, 248));
    ui_round_rect_vgrad(x0 + 2, y0 + 2, w - 4, h - 4, ui_rgba(255, 232, 72, 255), ui_rgba(235, 158, 12, 255));
    ui_round_rect_vgrad(x0 + 5, y0 + 5, w - 10, h - 10, ui_rgba(128, 242, 255, 195), ui_rgba(20, 124, 190, 195));
    ui_round_rect_vgrad(x0 + 6, y0 + 6, w - 12, h - 12, ui_rgba(14, 92, 156, 224), ui_rgba(6, 36, 74, 238));

    // Subtle underwater caustic light bands drifting slowly behind menu rows.
    for (int b = 0; b < 3; ++b)
    {
        const float wave = sinf(t_sec * 1.1f + (float)b * 2.1f);
        const int bx = x0 + 28 + b * 116 + (int)(wave * 10.0f);
        const int bw = 42;
        ui_rect_vgrad(bx, y0 + 40, bw, h - 52, ui_rgba(120, 236, 255, 18), ui_rgba(40, 160, 220, 4));
    }

    // 2. Floating Bikini Bottom background bubbles inside the window.
    static const struct { int base_x; int size; float speed; float phase; } kBubbles[8] = {
        {  14, 12, 20.0f, 0.0f },
        {  30,  8, 28.0f, 1.4f },
        { 334, 14, 18.0f, 2.7f },
        { 348,  9, 25.0f, 0.8f },
        {  18, 10, 22.0f, 3.9f },
        { 326, 10, 24.0f, 4.8f },
        { 112,  8, 16.0f, 2.0f },
        { 258,  9, 17.0f, 5.1f }
    };
    const float span_y = (float)(h - 56);
    for (int i = 0; i < 8; ++i)
    {
        float progress = fmodf(t_sec * kBubbles[i].speed + kBubbles[i].phase * 34.0f, span_y);
        int by = y0 + h - 18 - (int)progress;
        int bx = x0 + kBubbles[i].base_x + (int)(sinf(t_sec * 2.2f + kBubbles[i].phase) * 3.5f);
        if (by > y0 + 38 && by + kBubbles[i].size < y0 + h - 10)
        {
            ui_draw_deco(0, bx, by, kBubbles[i].size, ui_rgba(190, 246, 255, 108));
        }
    }

    // 3. Header bar with iconic Bikini Bottom sky flowers and bold 2x yellow title.
    const int hdr_x = x0 + 6;
    const int hdr_y = y0 + 6;
    const int hdr_w = w - 12;
    const int hdr_h = 28;
    ui_rect_vgrad(hdr_x, hdr_y, hdr_w, hdr_h, ui_rgba(26, 142, 218, 240), ui_rgba(12, 76, 140, 242));
    ui_rect_solid(hdr_x, hdr_y, hdr_w, 2, ui_rgba(148, 244, 255, 140));
    ui_rect_solid(hdr_x, hdr_y + hdr_h, hdr_w, 2, ui_rgba(255, 214, 52, 245));
    ui_rect_solid(hdr_x, hdr_y + hdr_h + 2, hdr_w, 1, ui_rgba(4, 20, 42, 220));

    // Gently breathing sky flowers flanking the title.
    const int fl_bob = (int)(sinf(t_sec * 2.6f) * 1.5f);
    ui_draw_deco(16, hdr_x + 12, hdr_y + 4 + fl_bob, 20, ui_rgba(110, 245, 255, 225));
    ui_draw_deco(16, hdr_x + hdr_w - 32, hdr_y + 4 - fl_bob, 20, ui_rgba(255, 148, 206, 225));
    ui_draw_deco(0, hdr_x + 36, hdr_y + 9 - fl_bob, 10, ui_rgba(255, 240, 130, 195));
    ui_draw_deco(0, hdr_x + hdr_w - 46, hdr_y + 9 + fl_bob, 10, ui_rgba(255, 240, 130, 195));

    // Double-shadow cartoon yellow header title.
    const char* title = "BFBB QUICK MENU";
    const int title_w = (int)strlen(title) * 16;
    const int title_x = x0 + (w - title_w) / 2;
    const int title_y = hdr_y + 6;
    ui_draw_text_pass(title_x + 2, title_y + 2, title, ui_rgba(4, 16, 36, 245), 2, 8);
    ui_draw_text_pass(title_x - 1, title_y + 1, title, ui_rgba(8, 28, 58, 190), 2, 8);
    ui_draw_text_pass(title_x, title_y, title, ui_rgba(255, 232, 62, 255), 2, 8);

    // 4. Menu rows (11 interactive rows).
    static const char* kLabels[PSP_QM_ITEM_COUNT] = {
        "FPS Overlay",
        "Overlay Pos",
        "FPS Limit",
        "Draw Preset",
        "Adaptive DD",
        "Draw Distance",
        "Rocket Btn",
        "Rocket Y",
        "Stick Curve",
        "Language",
        "Reset Defaults"
    };

    const int row_x = x0 + 14;
    const int row_w = w - 28;
    const int row_h = 14;
    const int rows_y0 = y0 + 38;
    const int row_pitch = 15;

    for (int i = 0; i < PSP_QM_ITEM_COUNT; ++i)
    {
        const int ry = rows_y0 + i * row_pitch;
        const bool sel = (i == s_qm.selected);

        if (sel)
        {
            ui_round_rect_vgrad(row_x, ry, row_w, row_h, ui_rgba(255, 224, 62, 250), ui_rgba(242, 168, 24, 245));
            ui_round_rect_vgrad(row_x + 1, ry + 1, row_w - 2, row_h - 2, ui_rgba(32, 162, 236, 235), ui_rgba(14, 92, 168, 238));
            ui_rect_solid(row_x + 3, ry + 1, row_w - 6, 1, ui_rgba(176, 248, 255, 165));

            // Bouncing golden-aqua bubble pointer on the selected item.
            const int pulse = (int)(sinf(t_sec * 6.0f) * 1.5f);
            ui_draw_deco(0, row_x + 5 + pulse, ry + 3, 12, ui_rgba(255, 238, 108, 245));
        }
        else if (i & 1)
        {
            ui_round_rect_vgrad(row_x, ry, row_w, row_h, ui_rgba(4, 22, 46, 78), ui_rgba(4, 22, 46, 78));
        }

        const uint32_t label_col = sel ? ui_rgba(255, 244, 112, 255) : ui_rgba(226, 246, 255, 245);
        ui_text(row_x + 22, ry + 3, kLabels[i], label_col, 1, 8);

        const int val_x = row_x + 160;
        const int val_w = row_w - 168;
        const uint32_t arrow_col = sel ? ui_rgba(255, 226, 68, 255) : ui_rgba(104, 186, 228, 200);

        if (i == PSP_QM_ITEM_OVERLAY)
        {
            const char* name = psp_qm_overlay_name(s_qm.overlay_mode);
            uint32_t vcol = (s_qm.overlay_mode == PSP_OVERLAY_OFF)
                                ? ui_rgba(176, 214, 236, 240)
                                : ui_rgba(112, 255, 148, 255);
            ui_text(val_x, ry + 3, "<", arrow_col, 1, 8);
            ui_text_centered(val_x + 10, val_w - 20, ry + 3, name, vcol, 1, 8);
            ui_text(val_x + val_w - 8, ry + 3, ">", arrow_col, 1, 8);
        }
        else if (i == PSP_QM_ITEM_CORNER)
        {
            const char* name = psp_qm_corner_name(s_qm.overlay_corner);
            const uint32_t vcol = (s_qm.overlay_mode == PSP_OVERLAY_OFF)
                                      ? ui_rgba(150, 190, 214, 210)
                                      : ui_rgba(242, 252, 255, 255);
            ui_text(val_x, ry + 3, "<", arrow_col, 1, 8);
            ui_text_centered(val_x + 10, val_w - 20, ry + 3, name, vcol, 1, 8);
            ui_text(val_x + val_w - 8, ry + 3, ">", arrow_col, 1, 8);
        }
        else if (i == PSP_QM_ITEM_FPS_CAP)
        {
            const char* name = psp_qm_fps_cap_name(s_qm.fps_cap);
            const uint32_t vcol = (s_qm.fps_cap <= 30)
                                      ? ui_rgba(255, 224, 96, 255)
                                      : ui_rgba(112, 255, 168, 255);
            ui_text(val_x, ry + 3, "<", arrow_col, 1, 8);
            ui_text_centered(val_x + 10, val_w - 20, ry + 3, name, vcol, 1, 8);
            ui_text(val_x + val_w - 8, ry + 3, ">", arrow_col, 1, 8);
        }
        else if (i == PSP_QM_ITEM_PRESET)
        {
            const char* name = psp_qm_preset_name(s_qm.preset_id);
            const uint32_t vcol = (s_qm.preset_id == PSP_PRESET_ORIGINAL)
                                      ? ui_rgba(108, 248, 216, 255)
                                      : ui_rgba(255, 236, 128, 255);
            ui_text(val_x, ry + 3, "<", arrow_col, 1, 8);
            ui_text_centered(val_x + 10, val_w - 20, ry + 3, name, vcol, 1, 8);
            ui_text(val_x + val_w - 8, ry + 3, ">", arrow_col, 1, 8);
        }
        else if (i == PSP_QM_ITEM_ADAPTIVE)
        {
            const char* name = psp_qm_adaptive_name(s_qm.adaptive_enabled);
            uint32_t vcol;
            if (s_qm.is_original())
                vcol = ui_rgba(150, 190, 214, 210);
            else if (s_qm.adaptive_enabled)
                vcol = ui_rgba(112, 255, 148, 255);
            else
                vcol = ui_rgba(176, 214, 236, 240);
            ui_text(val_x, ry + 3, "<", arrow_col, 1, 8);
            ui_text_centered(val_x + 10, val_w - 20, ry + 3, name, vcol, 1, 8);
            ui_text(val_x + val_w - 8, ry + 3, ">", arrow_col, 1, 8);
        }
        else if (i == PSP_QM_ITEM_DISTANCE)
        {
            // Interactive draw-distance slider (40..250m + ORIGINAL).
            const int bar_x = val_x + 2;
            const int bar_y = ry + 4;
            const int bar_w = 104;
            const int bar_h = 10;
            const float dd_span = PSP_DRAW_DISTANCE_MAX - PSP_DRAW_DISTANCE_MIN; // 210m
            const uint32_t bar_rim = sel ? ui_rgba(255, 224, 68, 245) : ui_rgba(72, 172, 224, 220);

            ui_rect_outline(bar_x, bar_y, bar_w, bar_h, 1, bar_rim, bar_rim);
            ui_rect_vgrad(bar_x + 1, bar_y + 1, bar_w - 2, bar_h - 2, ui_rgba(4, 24, 50, 235), ui_rgba(8, 42, 78, 235));

            const int inner_x = bar_x + 2;
            const int inner_y = bar_y + 2;
            const int inner_w = bar_w - 4; // 100 px
            const int inner_h = bar_h - 4; // 6 px

            if (s_qm.is_original())
            {
                ui_rect_vgrad(inner_x, inner_y, inner_w, inner_h,
                              ui_rgba(104, 252, 216, 255), ui_rgba(26, 178, 152, 255));
            }
            else if (s_qm.is_adaptive())
            {
                int px_min = (int)(((s_qm.draw_min - PSP_DRAW_DISTANCE_MIN) / dd_span) * (float)inner_w + 0.5f);
                int px_max = (int)(((s_qm.draw_max - PSP_DRAW_DISTANCE_MIN) / dd_span) * (float)inner_w + 0.5f);
                if (px_min < 0) px_min = 0;
                if (px_max > inner_w) px_max = inner_w;
                if (px_min > 0)
                {
                    ui_rect_vgrad(inner_x, inner_y, px_min, inner_h,
                                  ui_rgba(52, 156, 220, 220), ui_rgba(24, 96, 156, 220));
                }
                if (px_max > px_min)
                {
                    ui_rect_vgrad(inner_x + px_min, inner_y, px_max - px_min, inner_h,
                                  ui_rgba(255, 234, 78, 255), ui_rgba(245, 162, 20, 255));
                }
                if (s_qm.metrics.disp_draw_active && s_qm.metrics.disp_draw_dist >= PSP_DRAW_DISTANCE_MIN)
                {
                    int px_live = (int)(((s_qm.metrics.disp_draw_dist - PSP_DRAW_DISTANCE_MIN) / dd_span) * (float)inner_w + 0.5f);
                    if (px_live < 0) px_live = 0;
                    if (px_live > inner_w - 2) px_live = inner_w - 2;
                    ui_rect_solid(inner_x + px_live, bar_y + 1, 2, bar_h - 2, ui_rgba(255, 255, 255, 255));
                }
            }
            else
            {
                int px = (int)(((s_qm.draw_max - PSP_DRAW_DISTANCE_MIN) / dd_span) * (float)inner_w + 0.5f);
                if (px < 2) px = 2;
                if (px > inner_w) px = inner_w;
                ui_rect_vgrad(inner_x, inner_y, px, inner_h,
                              ui_rgba(255, 234, 78, 255), ui_rgba(245, 156, 20, 255));
                int thumb_x = inner_x + px - 2;
                if (thumb_x < inner_x) thumb_x = inner_x;
                ui_rect_solid(thumb_x, bar_y, 3, bar_h, ui_rgba(255, 255, 255, 255));
            }

            // Subtle 90m / 150m / 190m tick marks on the slider track.
            ui_rect_solid(inner_x + 24, bar_y + bar_h - 2, 1, 2, ui_rgba(180, 236, 255, 130));
            ui_rect_solid(inner_x + 52, bar_y + bar_h - 2, 1, 2, ui_rgba(180, 236, 255, 130));
            ui_rect_solid(inner_x + 71, bar_y + bar_h - 2, 1, 2, ui_rgba(180, 236, 255, 130));

            char dist_str[16];
            if (s_qm.is_original()) snprintf(dist_str, sizeof(dist_str), "ORIG");
            else s_qm.format_distance_value(dist_str, sizeof(dist_str));

            const uint32_t dcol = s_qm.is_original()
                                      ? ui_rgba(108, 248, 216, 255)
                                      : ui_rgba(255, 246, 168, 255);
            ui_text(bar_x + bar_w + 7, ry + 4, dist_str, dcol, 1, 7);
        }
        else if (i == PSP_QM_ITEM_ROCKET_BTN)
        {
            const char* name = psp_qm_rocket_btn_name(s_qm.rocket_btn);
            const uint32_t vcol = (s_qm.rocket_btn == PSP_ROCKET_BTN_L)
                                      ? ui_rgba(255, 216, 128, 255)
                                      : ui_rgba(112, 255, 168, 255);
            ui_text(val_x, ry + 4, "<", arrow_col, 1, 8);
            ui_text_centered(val_x + 10, val_w - 20, ry + 4, name, vcol, 1, 8);
            ui_text(val_x + val_w - 8, ry + 4, ">", arrow_col, 1, 8);
        }
        else if (i == PSP_QM_ITEM_ROCKET_Y)
        {
            const char* name = psp_qm_rocket_y_name(s_qm.rocket_y_invert);
            const uint32_t vcol = s_qm.rocket_y_invert
                                      ? ui_rgba(255, 216, 128, 255)
                                      : ui_rgba(112, 255, 168, 255);
            ui_text(val_x, ry + 4, "<", arrow_col, 1, 8);
            ui_text_centered(val_x + 10, val_w - 20, ry + 4, name, vcol, 1, 8);
            ui_text(val_x + val_w - 8, ry + 4, ">", arrow_col, 1, 8);
        }
        else if (i == PSP_QM_ITEM_STICK)
        {
            const char* name = psp_qm_stick_name(s_qm.stick_soft);
            const uint32_t vcol = s_qm.stick_soft
                                      ? ui_rgba(112, 255, 168, 255)
                                      : ui_rgba(255, 216, 128, 255);
            ui_text(val_x, ry + 3, "<", arrow_col, 1, 8);
            ui_text_centered(val_x + 10, val_w - 20, ry + 3, name, vcol, 1, 8);
            ui_text(val_x + val_w - 8, ry + 3, ">", arrow_col, 1, 8);
        }
        else if (i == PSP_QM_ITEM_LANGUAGE)
        {
            const bool avail = psp_loc_has_bundle() != 0;
            s_qm.language_available = avail;
            const char* name = psp_qm_lang_name(s_qm.language_ru, avail);
            const uint32_t vcol = !avail
                                      ? ui_rgba(150, 178, 196, 200)
                                      : (s_qm.language_ru ? ui_rgba(128, 255, 160, 255) : ui_rgba(170, 238, 255, 255));
            if (avail) ui_text(val_x, ry + 3, "<", arrow_col, 1, 8);
            ui_text_centered(val_x + 10, val_w - 20, ry + 3, name, vcol, 1, 8);
            if (avail) ui_text(val_x + val_w - 8, ry + 3, ">", arrow_col, 1, 8);
        }
        else if (i == PSP_QM_ITEM_RESET)
        {
            const uint32_t bcol = sel ? ui_rgba(255, 224, 108, 255) : ui_rgba(154, 210, 238, 215);
            ui_text_centered(val_x, val_w, ry + 3, "[X] RESET", bcol, 1, 8);
        }
    }

    // 5. Scene & Live Draw-Distance Status Strip.
    const int st_y = rows_y0 + PSP_QM_ITEM_COUNT * row_pitch + 4;
    const int st_h = 18;
    ui_round_rect_vgrad(row_x, st_y, row_w, st_h, ui_rgba(4, 22, 46, 200), ui_rgba(3, 16, 36, 215));
    ui_rect_solid(row_x + 2, st_y, row_w - 4, 1, ui_rgba(74, 192, 242, 165));

    char scene_status[48];
    if (!s_qm.scene_eligible)
    {
        snprintf(scene_status, sizeof(scene_status), "SCENE:%s  (INTERIOR/MENU)", s_qm.scene_tag);
    }
    else if (s_qm.metrics.disp_draw_active && s_qm.metrics.disp_draw_dist >= 39.5f)
    {
        snprintf(scene_status, sizeof(scene_status), "SCENE:%s  LIVE:%dm",
                 s_qm.scene_tag, (int)(s_qm.metrics.disp_draw_dist + 0.5f));
    }
    else if (s_qm.is_original())
    {
        snprintf(scene_status, sizeof(scene_status), "SCENE:%s  LIVE:ORIGINAL", s_qm.scene_tag);
    }
    else
    {
        snprintf(scene_status, sizeof(scene_status), "SCENE:%s  CAP:%dm",
                 s_qm.scene_tag, (int)(s_qm.draw_max + 0.5f));
    }
    ui_text(row_x + 8, st_y + 5, scene_status, ui_rgba(156, 234, 255, 255), 1, 7);

    if (s_qm.dirty_cfg || s_qm.dirty_draw)
    {
        ui_text(row_x + row_w - 72, st_y + 5, "SAVING...", ui_rgba(255, 224, 72, 255), 1, 7);
    }
    else if (s_qm.show_saved_banner(s_qm.anim_us))
    {
        ui_text(row_x + row_w - 54, st_y + 5, "SAVED!", ui_rgba(104, 255, 144, 255), 1, 7);
    }
    else
    {
        char live_fps[24];
        psp_qm_format_tenths_fixed(live_fps, sizeof(live_fps),
                                   psp_qm_to_tenths(s_qm.metrics.disp_fps, 0, 999), 4, " FPS");
        ui_text(row_x + row_w - 64, st_y + 5, live_fps, ui_rgba(255, 238, 128, 255), 1, 7);
    }

    // 6. Footer controls bar.
    const int ft_y = st_y + st_h + 6;
    ui_text(row_x + 4,   ft_y, "D-PAD", ui_rgba(255, 228, 68, 255), 1, 7);
    ui_text(row_x + 41,  ft_y, ":Move/Set", ui_rgba(206, 238, 255, 235), 1, 7);
    ui_text(row_x + 116, ft_y, "X", ui_rgba(104, 208, 255, 255), 1, 7);
    ui_text(row_x + 125, ft_y, ":Toggle", ui_rgba(206, 238, 255, 235), 1, 7);
    ui_text(row_x + 184, ft_y, "O", ui_rgba(255, 118, 128, 255), 1, 7);
    ui_text(row_x + 193, ft_y, ":Close", ui_rgba(206, 238, 255, 235), 1, 7);
    ui_text(row_x + row_w - 58, ft_y, "L+R+SEL", ui_rgba(148, 212, 242, 215), 1, 7);
}
} // namespace

extern "C" void psp_quick_menu_init(float init_draw_min, float init_draw_max)
{
    s_qm.init(init_draw_min, init_draw_max);
    s_qm_initialized = true;
    s_ov_valid = false;
    s_ov_bg_count = 0u;
    s_ov_txt_count = 0u;
    s_ov_bg_ptr = NULL;
    s_ov_txt_ptr = NULL;

    char buf[256];
    if (read_text_file_safe(kCfgPath, buf, sizeof(buf)))
    {
        s_qm.parse_cfg(buf);
    }
    psp_gu_set_fps_cap(s_qm.fps_cap);
    s_qm.language_available = (psp_loc_has_bundle() != 0);
    if (s_qm.language_explicit)
    {
        psp_loc_set_language(s_qm.language_ru ? PSP_LOC_LANG_RU : PSP_LOC_LANG_EN);
    }
    else
    {
        s_qm.language_ru = (psp_loc_get_language() == PSP_LOC_LANG_RU);
    }
    platform_log("QuickMenu: ready hotkey=L+R+SELECT overlay=%s corner=%s fps_cap=%d preset=%s adaptive=%s (%.0f..%.0f) lang=%s",
                 psp_qm_overlay_name(s_qm.overlay_mode),
                 psp_qm_corner_name(s_qm.overlay_corner),
                 s_qm.fps_cap,
                 psp_qm_preset_name(s_qm.preset_id),
                 psp_qm_adaptive_name(s_qm.adaptive_enabled),
                 (double)s_qm.draw_min, (double)s_qm.draw_max,
                 psp_qm_lang_name(s_qm.language_ru, s_qm.language_available));
}

extern "C" void psp_quick_menu_set_scene(const char* scene_tag, int eligible)
{
    if (!s_qm_initialized) return;
    s_qm.set_scene(scene_tag, eligible != 0);
}

extern "C" void psp_quick_menu_note_cpu_us(uint32_t cpu_us)
{
    if (!s_qm_initialized) return;
    s_qm.metrics.note_cpu_sample(platform_time_us(), cpu_us);
}

extern "C" void psp_quick_menu_flush_saves(int force)
{
    if (!s_qm_initialized) return;
    const uint64_t now_us = platform_time_us();
    if (!s_qm.should_flush_save(now_us, force != 0)) return;
    if (platform_power_suspended()) return;

    bool cfg_ok = false;
    bool draw_ok = false;

    if (s_qm.dirty_cfg)
    {
        char cfg[256];
        s_qm.format_cfg(cfg, sizeof(cfg));
        cfg_ok = write_text_file_safe(kCfgPath, cfg);
        if (cfg_ok)
        {
            platform_log("QuickMenu: saved %s (overlay=%s corner=%s fps_cap=%d adaptive=%s rocket_btn=%s rocket_y=%s stick=%s)",
                         kCfgPath, psp_qm_overlay_name(s_qm.overlay_mode),
                         psp_qm_corner_name(s_qm.overlay_corner),
                         s_qm.fps_cap,
                         psp_qm_adaptive_name(s_qm.adaptive_enabled),
                         psp_qm_rocket_btn_name(s_qm.rocket_btn),
                         psp_qm_rocket_y_name(s_qm.rocket_y_invert),
                         psp_qm_stick_name(s_qm.stick_soft));
        }
    }
    if (s_qm.dirty_draw)
    {
        char dd[64];
        s_qm.format_draw_distance_file(dd, sizeof(dd));
        draw_ok = write_text_file_safe(kDrawDistPath, dd);
        if (draw_ok)
        {
            platform_log("QuickMenu: saved %s (preset=%s range=%.0f..%.0f)",
                         kDrawDistPath, psp_qm_preset_name(s_qm.preset_id),
                         (double)s_qm.draw_min, (double)s_qm.draw_max);
        }
    }
    s_qm.mark_saved(now_us, cfg_ok, draw_ok);
}

extern "C" int psp_quick_menu_process_pad(uint32_t buttons, float stick_x, float stick_y,
                                          uint32_t* out_buttons)
{
    if (!s_qm_initialized)
    {
        if (out_buttons) *out_buttons = buttons;
        return 0;
    }

    const uint64_t now_us = platform_time_us();
    bool draw_changed = false;
    bool flush_save = false;
    s_qm.language_available = (psp_loc_has_bundle() != 0);
    const bool prev_lang_ru = s_qm.language_ru;
    const bool was_open = s_qm.open;
    const int prev_fps_cap = s_qm.fps_cap;
    const bool menu_active = s_qm.handle_input(buttons, stick_x, stick_y, now_us,
                                               out_buttons, &draw_changed, &flush_save);
    if (s_qm.open != was_open)
    {
        platform_log("QuickMenu: %s (scene=%s)", s_qm.open ? "opened" : "closed", s_qm.scene_tag);
    }
    if (s_qm.fps_cap != prev_fps_cap)
    {
        psp_gu_set_fps_cap(s_qm.fps_cap);
        platform_log("QuickMenu: live fps_cap=%d", s_qm.fps_cap);
    }
    if (s_qm.language_ru != prev_lang_ru)
    {
        psp_loc_set_language(s_qm.language_ru ? PSP_LOC_LANG_RU : PSP_LOC_LANG_EN);
    }
    if (draw_changed)
    {
        psp_gu_set_scene_draw_default_cap(0.0f);
        psp_gu_set_draw_distance_range(s_qm.draw_min, s_qm.draw_max);
        platform_log("QuickMenu: live draw_distance=%.0f..%.0f preset=%s adaptive=%s",
                     (double)s_qm.draw_min, (double)s_qm.draw_max,
                     psp_qm_preset_name(s_qm.preset_id),
                     psp_qm_adaptive_name(s_qm.adaptive_enabled));
    }
    if (flush_save)
    {
        psp_quick_menu_flush_saves(1);
    }
    return menu_active ? 1 : 0;
}

extern "C" int psp_quick_menu_rocket_btn(void)
{
    if (!s_qm_initialized) return PSP_ROCKET_BTN_DDOWN;
    return s_qm.rocket_btn;
}

extern "C" int psp_quick_menu_rocket_y_invert(void)
{
    if (!s_qm_initialized) return 0;
    return s_qm.rocket_y_invert ? 1 : 0;
}

extern "C" int psp_quick_menu_stick_soft(void)
{
    if (!s_qm_initialized) return 1;
    return s_qm.stick_soft ? 1 : 0;
}

extern "C" int psp_quick_menu_is_open(void)
{
    return (s_qm_initialized && s_qm.open) ? 1 : 0;
}

extern "C" int psp_quick_menu_wants_render(void)
{
    if (!s_qm_initialized) return 0;
    return s_qm.wants_render() ? 1 : 0;
}

extern "C" void psp_quick_menu_on_frame_present(uint32_t fallback_work_us,
                                                float live_draw_dist, int draw_active)
{
    if (!s_qm_initialized) return;
    const uint64_t now_us = platform_time_us();
    s_qm.anim_us = now_us;
    s_qm.metrics.on_present(now_us, fallback_work_us, live_draw_dist, draw_active != 0);
    if (s_qm.dirty_cfg || s_qm.dirty_draw)
    {
        psp_quick_menu_flush_saves(0);
    }
}

extern "C" void psp_quick_menu_render_gu(void)
{
    if (!s_qm_initialized || !s_qm.wants_render()) return;
    build_ui_assets();

    s_ui_tex_bound_font = false;
    s_ui_tex_bound_deco = false;

    // Clean 2D screen-space GU state (called right before reset_gu_state_cache + sceGuFinish).
    sceGuOffset(2048 - kScrW / 2, 2048 - kScrH / 2);
    sceGuViewport(2048, 2048, kScrW, kScrH);
    sceGuScissor(0, 0, kScrW, kScrH);
    sceGuEnable(GU_SCISSOR_TEST);
    sceGuDisable(GU_FOG);
    sceGuDisable(GU_LIGHTING);
    sceGuDisable(GU_DEPTH_TEST);
    sceGuDepthMask(GU_TRUE);
    sceGuDisable(GU_CULL_FACE);
    sceGuDisable(GU_ALPHA_TEST);
    sceGuDisable(GU_TEXTURE_2D);
    sceGuTexMapMode(GU_TEXTURE_COORDS, 0, 0);
    sceGuShadeModel(GU_SMOOTH);
    sceGuEnable(GU_BLEND);
    sceGuBlendFunc(GU_ADD, GU_SRC_ALPHA, GU_ONE_MINUS_SRC_ALPHA, 0, 0);

    // Draw menu first (only touching s_ui_vbuf when open), then cached FPS overlay on top.
    if (s_qm.open)
    {
        s_ui_slot ^= 1u;
        s_ui_used = 0u;
        draw_quick_menu();
    }
    draw_fps_overlay();
}
