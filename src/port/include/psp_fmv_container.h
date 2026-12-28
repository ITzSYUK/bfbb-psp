#ifndef BFBB_PSP_FMV_CONTAINER_H
#define BFBB_PSP_FMV_CONTAINER_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <ctype.h>

// Open-source streaming MJPEG + PCM container ("PMJ1") for PSP hardware sceJpeg
// playback in iFMVPlay (Plan §6.6, zero closed Bink SDK code).
//
// Little-endian file layout:
//   [PspFmvHeader: 40 bytes]
//   Repeat frame_count times:
//     [PspFmvFrameHeader: 12 bytes]
//     [jpeg_bytes of baseline YUV420p JPEG (<= 480x272)]
//     [audio_bytes of interleaved 16-bit LE PCM]

static const uint32_t PSP_FMV_MAGIC = 0x314A4D50u; // "PMJ1" LE
static const uint32_t PSP_FMV_VERSION = 1u;
static const uint32_t PSP_FMV_MAX_WIDTH = 480u;
static const uint32_t PSP_FMV_MAX_HEIGHT = 272u;
static const uint32_t PSP_FMV_MAX_JPEG_BYTES = 256u * 1024u;
static const uint32_t PSP_FMV_MAX_AUDIO_BYTES = 32u * 1024u;
static const uint32_t PSP_FMV_MAX_FRAMES = 60u * 60u * 30u; // 30 min @ 60 fps

struct PspFmvHeader
{
    uint32_t magic;
    uint32_t version;
    uint16_t width;
    uint16_t height;
    uint32_t fps_num;
    uint32_t fps_den;
    uint32_t audio_rate;
    uint16_t audio_channels;
    uint16_t reserved;
    uint32_t frame_count;
    uint32_t max_jpeg_bytes;
    uint32_t max_audio_bytes;
};

struct PspFmvFrameHeader
{
    uint32_t jpeg_bytes;
    uint32_t audio_bytes;
    uint32_t pts_us;
};

typedef char psp_fmv_hdr_size_ok[(sizeof(PspFmvHeader) == 40u) ? 1 : -1];
typedef char psp_fmv_fhdr_size_ok[(sizeof(PspFmvFrameHeader) == 12u) ? 1 : -1];

inline bool psp_fmv_validate_header(const PspFmvHeader& h)
{
    if (h.magic != PSP_FMV_MAGIC || h.version != PSP_FMV_VERSION) return false;
    if (h.width == 0u || h.height == 0u ||
        h.width > PSP_FMV_MAX_WIDTH || h.height > PSP_FMV_MAX_HEIGHT) return false;
    if ((h.width & 15u) != 0u || (h.height & 15u) != 0u) return false; // sceJpeg 16x16 MCU alignment
    if (h.fps_num == 0u || h.fps_den == 0u) return false;
    if (h.frame_count == 0u || h.frame_count > PSP_FMV_MAX_FRAMES) return false;
    if (h.max_jpeg_bytes == 0u || h.max_jpeg_bytes > PSP_FMV_MAX_JPEG_BYTES) return false;
    if (h.max_audio_bytes > PSP_FMV_MAX_AUDIO_BYTES) return false;
    if (h.audio_rate != 0u)
    {
        if (h.audio_rate != 22050u && h.audio_rate != 44100u) return false;
        if (h.audio_channels != 1u && h.audio_channels != 2u) return false;
    }
    return true;
}

inline bool psp_fmv_validate_frame(const PspFmvHeader& h, const PspFmvFrameHeader& fh)
{
    if (fh.jpeg_bytes > h.max_jpeg_bytes) return false;
    if (fh.audio_bytes > h.max_audio_bytes) return false;
    if (h.audio_rate != 0u)
    {
        const uint32_t sample_bytes = (uint32_t)h.audio_channels * 2u;
        if (sample_bytes == 0u || (fh.audio_bytes % sample_bytes) != 0u) return false;
    }
    return true;
}

// Normalize a BFBB FMV path like "FMV\\HILogo.bik" or "/FMV/NickLogo.pss" -> "FMV/HILogo.pmj".
inline bool psp_fmv_resolve_path(const char* raw_name, char* out_buf, size_t out_cap, bool uppercase)
{
    if (!raw_name || !out_buf || out_cap < 8u) return false;
    while (*raw_name == '/' || *raw_name == '\\') ++raw_name;
    if (!*raw_name) return false;

    size_t len = 0u;
    const char* p = raw_name;
    while (*p && len + 5u < out_cap)
    {
        char c = (*p == '\\') ? '/' : *p;
        if (uppercase) c = (char)toupper((unsigned char)c);
        out_buf[len++] = c;
        ++p;
    }
    if (*p != '\0') return false;
    out_buf[len] = '\0';

    // Strip known source extension (.bik, .pss, .bkp, .pmj)
    size_t dot = len;
    for (size_t i = len; i > 0u; --i)
    {
        if (out_buf[i - 1u] == '/') break;
        if (out_buf[i - 1u] == '.')
        {
            dot = i - 1u;
            break;
        }
    }
    if (dot + 5u > out_cap) return false;
    const char* ext = uppercase ? ".PMJ" : ".pmj";
    memcpy(out_buf + dot, ext, 5u);
    return true;
}

inline uint16_t psp_fmv_rgba_to_rgb565(uint32_t rgba)
{
    return (uint16_t)(((rgba & 0x00F80000u) >> 8u) |
                      ((rgba & 0x0000FC00u) >> 5u) |
                      ((rgba & 0x000000F8u) >> 3u));
}

inline void psp_fmv_blit_rgba_to_fb565(const uint32_t* rgba, uint32_t w, uint32_t h,
                                       uint16_t* fb565, uint32_t fb_stride,
                                       uint32_t scr_w, uint32_t scr_h)
{
    if (!rgba || !fb565 || w == 0u || h == 0u || w > scr_w || h > scr_h) return;
    const uint32_t ox = (scr_w - w) >> 1u;
    const uint32_t oy = (scr_h - h) >> 1u;
    for (uint32_t y = 0u; y < scr_h; ++y)
    {
        uint16_t* dst = fb565 + y * fb_stride;
        if (y < oy || y >= oy + h)
        {
            memset(dst, 0, scr_w * sizeof(uint16_t));
            continue;
        }
        if (ox > 0u) memset(dst, 0, ox * sizeof(uint16_t));
        const uint32_t* src = rgba + (y - oy) * w;
        uint16_t* row = dst + ox;
        uint32_t x = 0u;
        const uint32_t w2 = w & ~1u;
        for (; x < w2; x += 2u)
        {
            const uint32_t c0 = src[x];
            const uint32_t c1 = src[x + 1u];
            const uint32_t p0 = ((c0 & 0x00F80000u) >> 8u) |
                                ((c0 & 0x0000FC00u) >> 5u) |
                                ((c0 & 0x000000F8u) >> 3u);
            const uint32_t p1 = ((c1 & 0x00F80000u) >> 8u) |
                                ((c1 & 0x0000FC00u) >> 5u) |
                                ((c1 & 0x000000F8u) >> 3u);
            const uint32_t pair = p0 | (p1 << 16u);
            memcpy(row + x, &pair, sizeof(pair));
        }
        if (x < w)
        {
            row[x] = psp_fmv_rgba_to_rgb565(src[x]);
        }
        const uint32_t right_off = ox + w;
        if (right_off < scr_w) memset(dst + right_off, 0, (scr_w - right_off) * sizeof(uint16_t));
    }
}

// Fill an output PCM buffer with a short linear ramp from last_samples[] to 0 followed by silence,
// avoiding an audible pop when playback is skipped or stopped mid-waveform.
inline void psp_fmv_build_fadeout_pcm(int16_t* dst, uint32_t total_samples, uint32_t channels,
                                      const int16_t* last_samples, uint32_t ramp_samples)
{
    if (!dst || total_samples == 0u || (channels != 1u && channels != 2u)) return;
    const uint32_t ramp = (ramp_samples < total_samples) ? ramp_samples : total_samples;
    if (last_samples && ramp > 0u)
    {
        for (uint32_t i = 0u; i < ramp; ++i)
        {
            const int32_t num = (int32_t)(ramp - 1u - i);
            for (uint32_t c = 0u; c < channels; ++c)
            {
                dst[i * channels + c] = (int16_t)(((int32_t)last_samples[c] * num) / (int32_t)ramp);
            }
        }
    }
    const uint32_t zero_start = (last_samples && ramp > 0u) ? ramp : 0u;
    if (zero_start < total_samples)
    {
        memset(dst + zero_start * channels, 0,
               (size_t)(total_samples - zero_start) * channels * sizeof(int16_t));
    }
}

inline bool psp_fmv_should_skip(bool skippable, float elapsed_sec, float min_time_sec,
                                uint32_t pressed_mask, uint32_t allowed_mask)
{
    if (!skippable) return false;
    if (elapsed_sec < min_time_sec) return false;
    if (pressed_mask == 0u) return false;
    return (allowed_mask == 0u) || ((pressed_mask & allowed_mask) != 0u);
}

#endif // BFBB_PSP_FMV_CONTAINER_H
