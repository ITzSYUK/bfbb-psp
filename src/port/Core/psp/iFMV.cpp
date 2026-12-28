/*
 * Open-source PSP hardware MJPEG + PCM FMV player for iFMVPlay (Plan §6.6).
 * Uses PSPSDK sceUtilityLoadAvModule(PSP_AV_MODULE_AVCODEC) + sceJpeg* on ME
 * with automatic psp_audio_me_hold() coordination, and cleanly skips when the
 * converted .pmj video asset is not installed on ms0:.
 */

#include "iFMV.h"
#include "psp_audio.h"
#include "psp_fmv_container.h"
#include "psp_me_mist.h"
#include "psp_edram.h"
#include "rw_psp_internal.h"

extern "C" {
#include "platform.h"
}

#include <pspkernel.h>
#include <pspdisplay.h>
#include <pspge.h>
#include <pspaudio.h>
#include <pspctrl.h>
#include <pspjpeg.h>
#include <psputility_avmodules.h>
#include <ctype.h>
#include <stdio.h>
#include <string.h>

extern "C" bool psp_port_exit_requested(void);

namespace
{
const uint32_t kScrW = 480u;
const uint32_t kScrH = 272u;
const uint32_t kFbStride = 512u;
const uint32_t kFbBytes = kFbStride * kScrH * 2u;
const size_t kReadAheadCap = 64u * 1024u;
const uint32_t kAudioSlots = 3u;
const uint32_t kFadeOutSamples = 256u;

uint8_t* align_up_64(void* raw)
{
    uintptr_t p = (uintptr_t)raw;
    return (uint8_t*)((p + 63u) & ~(uintptr_t)63u);
}

struct PmjStreamReader
{
    SceUID fd;
    uint8_t* raw_buf;
    uint8_t* buf;
    size_t cap;
    size_t pos;
    size_t len;
    uint64_t read_us;

    void init(SceUID file_fd, size_t capacity)
    {
        fd = file_fd;
        cap = capacity;
        pos = 0u;
        len = 0u;
        read_us = 0u;
        raw_buf = (uint8_t*)platform_allocate(capacity + 64u);
        buf = raw_buf ? align_up_64(raw_buf) : NULL;
    }

    void close()
    {
        if (raw_buf)
        {
            platform_free(raw_buf);
            raw_buf = NULL;
            buf = NULL;
        }
        pos = 0u;
        len = 0u;
    }

    bool read_exact(void* dst, size_t bytes)
    {
        if (bytes == 0u) return true;
        uint8_t* out = (uint8_t*)dst;
        size_t left = bytes;
        while (left > 0u)
        {
            if (buf && pos < len)
            {
                const size_t avail = len - pos;
                const size_t take = (avail < left) ? avail : left;
                memcpy(out, buf + pos, take);
                pos += take;
                out += take;
                left -= take;
                continue;
            }
            if (!buf || left >= cap)
            {
                const uint64_t t0 = platform_time_us();
                const int got = platform_ms_read_chunked((int)fd, out, left);
                read_us += platform_time_us() - t0;
                if (got <= 0) return false;
                out += (size_t)got;
                left -= (size_t)got;
            }
            else
            {
                const uint64_t t0 = platform_time_us();
                const int got = platform_ms_read_chunked((int)fd, buf, cap);
                read_us += platform_time_us() - t0;
                if (got <= 0) return false;
                pos = 0u;
                len = (size_t)got;
            }
        }
        return true;
    }
};

bool marker_exists(const char* name)
{
    platform_ms_io_lock();
    SceUID fd = sceIoOpen(name, PSP_O_RDONLY, 0);
    if (fd >= 0) sceIoClose(fd);
    platform_ms_io_unlock();
    return fd >= 0;
}

void dump_fb565_tga(const char* resolved_pmj, const uint16_t* fb565)
{
    char stem[64];
    const char* slash = strrchr(resolved_pmj, '/');
    const char* base = slash ? (slash + 1) : resolved_pmj;
    size_t n = 0u;
    while (base[n] && base[n] != '.' && n + 1u < sizeof(stem))
    {
        stem[n] = (char)tolower((unsigned char)base[n]);
        ++n;
    }
    stem[n] = '\0';
    if (n == 0u) strcpy(stem, "fmv");

    char out_path[96];
    snprintf(out_path, sizeof(out_path), "fmv_%s.tga", stem);
    FILE* f = fopen(out_path, "wb");
    if (!f) return;

    uint8_t hdr[18];
    memset(hdr, 0, sizeof(hdr));
    hdr[2] = 2; // uncompressed true-color TGA
    hdr[12] = (uint8_t)(kScrW & 0xFFu);
    hdr[13] = (uint8_t)((kScrW >> 8u) & 0xFFu);
    hdr[14] = (uint8_t)(kScrH & 0xFFu);
    hdr[15] = (uint8_t)((kScrH >> 8u) & 0xFFu);
    hdr[16] = 24;
    hdr[17] = 0x20; // top-left origin
    fwrite(hdr, 1, sizeof(hdr), f);

    uint8_t row_bgr[kScrW * 3u];
    for (uint32_t y = 0u; y < kScrH; ++y)
    {
        const uint16_t* line = fb565 + y * kFbStride;
        for (uint32_t x = 0u; x < kScrW; ++x)
        {
            const uint16_t px = line[x];
            const uint8_t r = (uint8_t)((px & 0x1Fu) << 3u);
            const uint8_t g = (uint8_t)(((px >> 5u) & 0x3Fu) << 2u);
            const uint8_t b = (uint8_t)(((px >> 11u) & 0x1Fu) << 3u);
            row_bgr[x * 3u + 0u] = (uint8_t)(b | (b >> 5u));
            row_bgr[x * 3u + 1u] = (uint8_t)(g | (g >> 6u));
            row_bgr[x * 3u + 2u] = (uint8_t)(r | (r >> 5u));
        }
        fwrite(row_bgr, 1, sizeof(row_bgr), f);
    }
    fclose(f);
    platform_log("iFMVPlay: saved screenshot '%s'", out_path);
}

SceUID open_fmv_file(const char* raw_name, char* out_path, size_t out_cap)
{
    for (int pass = 0; pass < 2; ++pass)
    {
        if (!psp_fmv_resolve_path(raw_name, out_path, out_cap, pass == 1))
            continue;
        platform_ms_io_lock();
        SceUID fd = sceIoOpen(out_path, PSP_O_RDONLY, 0);
        platform_ms_io_unlock();
        if (fd >= 0) return fd;
    }
    psp_fmv_resolve_path(raw_name, out_path, out_cap, false);
    return -1;
}

uint32_t poll_skip_mask(uint32_t& prev_raw)
{
    SceCtrlData pad;
    memset(&pad, 0, sizeof(pad));
    if (sceCtrlPeekBufferPositive(&pad, 1) <= 0) return 0u;
    uint32_t pressed = pad.Buttons & ~prev_raw;
    prev_raw = pad.Buttons;
    // Map PSP buttons strictly to BFBB XPAD_BUTTON_* bitmask (xPad.h):
    //   START = 0x00000001, X (Cross / GC A) = 0x00010000, O (Circle / GC X) = 0x00020000.
    // Logos pass buttons=0x10000 (Cross); cutscenes pass buttons=0x10001 (Cross|Start).
    uint32_t mask = 0u;
    if (pressed & PSP_CTRL_START) mask |= 0x00000001u;
    if (pressed & PSP_CTRL_CROSS) mask |= 0x00010000u;
    if (pressed & PSP_CTRL_CIRCLE) mask |= 0x00020000u;
    if (pressed & (PSP_CTRL_SQUARE | PSP_CTRL_TRIANGLE)) mask |= 0x00040000u;
    return mask;
}
} // namespace

U32 iFMVPlay(char* filename, U32 buttons, F32 time, bool skippable, bool /*lockController*/)
{
    if (!filename || !filename[0]) return 0u;

    char resolved[128];
    resolved[0] = '\0';
    SceUID fd = open_fmv_file(filename, resolved, sizeof(resolved));
    if (fd < 0)
    {
        platform_log("iFMVPlay: missing '%s' (resolved '%s') — skipped", filename, resolved);
        return 0u;
    }

    PmjStreamReader reader;
    reader.init(fd, kReadAheadCap);

    PspFmvHeader hdr;
    if (!reader.read_exact(&hdr, sizeof(hdr)) || !psp_fmv_validate_header(hdr))
    {
        platform_log("iFMVPlay: invalid PMJ1 header in '%s' — skipped", resolved);
        reader.close();
        platform_ms_io_lock();
        sceIoClose(fd);
        platform_ms_io_unlock();
        return 0u;
    }

    const int me_before = psp_me_is_active();
    const bool want_shot = marker_exists("fmvshot.txt");

    // Flush any pending async GE draw AND pending display swap before taking over EDRAM fb0/fb1.
    psp_gu_finish_present();
    psp_audio_me_hold(true);

    bool avcodec_loaded = false;
    bool jpeg_inited = false;
    bool jpeg_created = false;
    int audio_ch = -1;
    uint32_t ch_samples = 0u;
    uint32_t out_frame_bytes = 0u;
    bool upsample_2x = false;

    uint8_t* jpeg_buf_raw = NULL;
    uint8_t* rgba_buf_raw = NULL;
    uint8_t* pcm_buf_raw = NULL;
    uint8_t* pcm_out_raw = NULL;
    uint8_t* jpeg_buf = NULL;
    uint32_t* rgba_buf = NULL;
    uint8_t* pcm_slots[kAudioSlots] = { NULL, NULL, NULL };
    uint8_t* out_slots[kAudioSlots] = { NULL, NULL, NULL };
    size_t pcm_slot_stride = 0u;
    size_t out_slot_stride = 0u;
    U32 ret_mask = 0u;

    int rc = sceUtilityLoadAvModule(PSP_AV_MODULE_AVCODEC);
    if (rc >= 0 || (uint32_t)rc == 0x80110F02u) // already loaded
    {
        avcodec_loaded = (rc >= 0);
        int irc = sceJpegInitMJpeg();
        if (irc >= 0)
        {
            jpeg_inited = true;
            int crc = sceJpegCreateMJpeg((int)hdr.width, (int)hdr.height);
            if (crc >= 0)
            {
                jpeg_created = true;
            }
            else
            {
                rc = crc;
            }
        }
        else
        {
            rc = irc;
        }
    }

    const size_t rgba_bytes = (size_t)hdr.width * (size_t)hdr.height * 4u;
    const size_t rgba_aligned_bytes = (rgba_bytes + 63u) & ~(size_t)63u;

    if (jpeg_created)
    {
        jpeg_buf_raw = (uint8_t*)platform_allocate(hdr.max_jpeg_bytes + 128u);
        rgba_buf_raw = (uint8_t*)platform_allocate(rgba_aligned_bytes + 128u);
        if (jpeg_buf_raw) jpeg_buf = align_up_64(jpeg_buf_raw);
        if (rgba_buf_raw) rgba_buf = (uint32_t*)align_up_64(rgba_buf_raw);

        if (hdr.audio_rate > 0u && hdr.max_audio_bytes > 0u)
        {
            upsample_2x = (hdr.audio_rate == 22050u);
            uint32_t src_samples = (uint32_t)(((uint64_t)hdr.audio_rate * hdr.fps_den) / hdr.fps_num);
            ch_samples = upsample_2x ? (src_samples * 2u) : src_samples;
            ch_samples = (ch_samples + 63u) & ~63u;
            if (ch_samples < 64u) ch_samples = 64u;
            if (ch_samples > 4096u) ch_samples = 4096u;
            out_frame_bytes = ch_samples * (uint32_t)hdr.audio_channels * 2u;

            const size_t pcm_cap = (hdr.max_audio_bytes > out_frame_bytes)
                ? (size_t)hdr.max_audio_bytes : (size_t)out_frame_bytes;
            pcm_slot_stride = (pcm_cap + 63u) & ~(size_t)63u;
            pcm_buf_raw = (uint8_t*)platform_allocate(pcm_slot_stride * kAudioSlots + 128u);
            if (pcm_buf_raw)
            {
                uint8_t* base = align_up_64(pcm_buf_raw);
                for (uint32_t s = 0u; s < kAudioSlots; ++s)
                {
                    pcm_slots[s] = base + (size_t)s * pcm_slot_stride;
                }
            }
            if (upsample_2x)
            {
                out_slot_stride = ((size_t)out_frame_bytes + 63u) & ~(size_t)63u;
                pcm_out_raw = (uint8_t*)platform_allocate(out_slot_stride * kAudioSlots + 128u);
                if (pcm_out_raw)
                {
                    uint8_t* base = align_up_64(pcm_out_raw);
                    for (uint32_t s = 0u; s < kAudioSlots; ++s)
                    {
                        out_slots[s] = base + (size_t)s * out_slot_stride;
                    }
                }
            }
        }
    }

    if (!jpeg_created || !jpeg_buf || !rgba_buf)
    {
        platform_log("iFMVPlay: hardware sceJpeg unavailable for '%s' (rc=0x%08X) — skipped",
                     resolved, (unsigned)rc);
    }
    else
    {
        if (hdr.audio_rate > 0u && pcm_slots[0] && (!upsample_2x || out_slots[0]))
        {
            int fmt = (hdr.audio_channels == 2u) ? PSP_AUDIO_FORMAT_STEREO : PSP_AUDIO_FORMAT_MONO;
            audio_ch = sceAudioChReserve(PSP_AUDIO_NEXT_CHANNEL, (int)ch_samples, fmt);
            if (audio_ch < 0)
            {
                platform_log("iFMVPlay: sceAudioChReserve failed (rc=0x%08X) — video only",
                             (unsigned)audio_ch);
            }
        }

        uint8_t* const edram = (uint8_t*)sceGeEdramGetAddr();
        uint32_t fb_idx = 0u;
        uint32_t audio_slot = 0u;
        uint32_t audio_submitted = 0u;
        int16_t last_audio_samples[2] = { 0, 0 };
        const uint64_t audio_frame_us = (ch_samples > 0u)
            ? ((uint64_t)ch_samples * 1000000ULL) / 44100ULL : 0ULL;
        const size_t out_flush_bytes = ((size_t)out_frame_bytes + 63u) & ~(size_t)63u;
        uint32_t last_vcount = (uint32_t)sceDisplayGetVcount();
        uint32_t prev_raw = 0u;
        (void)poll_skip_mask(prev_raw);

        uint64_t t_start = platform_time_us();
        uint64_t dec_us = 0u;
        uint64_t blit_us = 0u;
        uint64_t max_work_us = 0u;
        uint32_t decoded_frames = 0u;
        uint32_t decode_errors = 0u;
        int first_dec_err = 0;
        uint32_t first_err_frame = 0u;
        uint32_t first_err_bytes = 0u;
        uint32_t audio_errors = 0u;
        uint32_t audio_late = 0u;
        const uint32_t shot_frame = hdr.frame_count / 2u;
        bool shot_saved = false;

        platform_log("iFMVPlay: playing '%s' (%ux%u, %u frames, %u/%ufps, audio=%uHz/%uch ch_samp=%u)",
                     resolved, (unsigned)hdr.width, (unsigned)hdr.height,
                     (unsigned)hdr.frame_count, (unsigned)hdr.fps_num, (unsigned)hdr.fps_den,
                     (unsigned)hdr.audio_rate, (unsigned)hdr.audio_channels,
                     (unsigned)ch_samples);

        for (uint32_t fi = 0u; fi < hdr.frame_count; ++fi)
        {
            if (psp_port_exit_requested() || !platform_running()) break;
            if (platform_power_suspended())
            {
                const uint64_t sleep_t0 = platform_time_us();
                while (platform_power_suspended() && platform_running() && !psp_port_exit_requested())
                {
                    sceKernelDelayThread(20000u);
                }
                t_start += platform_time_us() - sleep_t0;
                if (psp_port_exit_requested() || !platform_running()) break;
            }

            const uint64_t frame_work_t0 = platform_time_us();
            const uint64_t elapsed_before_us = frame_work_t0 - t_start;
            const uint32_t pre_pressed = poll_skip_mask(prev_raw);
            if (psp_fmv_should_skip(skippable, (float)elapsed_before_us * 1e-6f, time, pre_pressed, buttons))
            {
                ret_mask = pre_pressed;
                break;
            }

            uint8_t* const pcm_buf = pcm_slots[audio_slot];
            uint8_t* const pcm_out = out_slots[audio_slot];

            PspFmvFrameHeader fh;
            if (!reader.read_exact(&fh, sizeof(fh)) || !psp_fmv_validate_frame(hdr, fh)) break;
            if (fh.jpeg_bytes > 0u && !reader.read_exact(jpeg_buf, fh.jpeg_bytes)) break;
            if (fh.audio_bytes > 0u)
            {
                if (pcm_buf)
                {
                    if (!reader.read_exact(pcm_buf, fh.audio_bytes)) break;
                }
                else
                {
                    // Drain/discard audio bytes so the next frame header stays aligned on OOM.
                    uint8_t discard[512];
                    uint32_t rem = fh.audio_bytes;
                    bool ok = true;
                    while (rem > 0u)
                    {
                        const uint32_t chunk = rem > sizeof(discard) ? (uint32_t)sizeof(discard) : rem;
                        if (!reader.read_exact(discard, chunk)) { ok = false; break; }
                        rem -= chunk;
                    }
                    if (!ok) break;
                }
            }

            if (fh.jpeg_bytes > 0u)
            {
                const size_t jpg_flush = (fh.jpeg_bytes + 63u) & ~(size_t)63u;
                sceKernelDcacheWritebackRange(jpeg_buf, (unsigned int)jpg_flush);
                sceKernelDcacheWritebackInvalidateRange(rgba_buf, (unsigned int)rgba_aligned_bytes);

                const uint64_t td0 = platform_time_us();
                int dec = sceJpegDecodeMJpeg(jpeg_buf, (SceSize)fh.jpeg_bytes, (u8*)rgba_buf, 0u);
                dec_us += platform_time_us() - td0;

                if (dec >= 0)
                {
                    sceKernelDcacheInvalidateRange(rgba_buf, (unsigned int)rgba_aligned_bytes);
                    const uint64_t tb0 = platform_time_us();
                    uint16_t* dst_fb = (uint16_t*)(edram + (size_t)fb_idx * (size_t)kFbBytes);
                    psp_fmv_blit_rgba_to_fb565(rgba_buf, hdr.width, hdr.height, dst_fb, kFbStride, kScrW, kScrH);
                    sceKernelDcacheWritebackRange(dst_fb, kFbBytes);
                    blit_us += platform_time_us() - tb0;

                    if (want_shot && !shot_saved && fi == shot_frame)
                    {
                        dump_fb565_tga(resolved, dst_fb);
                        shot_saved = true;
                    }

                    if (audio_ch >= 0)
                    {
                        // Avoid overwriting the buffer queued on the current VBlank,
                        // without blocking unnecessarily before audio submission.
                        if ((uint32_t)sceDisplayGetVcount() == last_vcount)
                        {
                            sceDisplayWaitVblankStart();
                        }
                        sceDisplaySetFrameBuf(dst_fb, (int)kFbStride, PSP_DISPLAY_PIXEL_FORMAT_565,
                                              PSP_DISPLAY_SETBUF_NEXTFRAME);
                        last_vcount = (uint32_t)sceDisplayGetVcount();
                    }
                    else
                    {
                        sceDisplayWaitVblankStart();
                        sceDisplaySetFrameBuf(dst_fb, (int)kFbStride, PSP_DISPLAY_PIXEL_FORMAT_565,
                                              PSP_DISPLAY_SETBUF_NEXTFRAME);
                        last_vcount = (uint32_t)sceDisplayGetVcount();
                    }
                    fb_idx ^= 1u;
                    ++decoded_frames;
                }
                else
                {
                    if (decode_errors == 0u)
                    {
                        first_dec_err = dec;
                        first_err_frame = fi;
                        first_err_bytes = fh.jpeg_bytes;
                    }
                    ++decode_errors;
                }
            }

            if (audio_ch >= 0 && pcm_buf)
            {
                uint8_t* play_ptr = pcm_buf;
                if (upsample_2x && pcm_out)
                {
                    const int16_t* src = (const int16_t*)pcm_buf;
                    int16_t* dst = (int16_t*)pcm_out;
                    const uint32_t in_frames = fh.audio_bytes / ((uint32_t)hdr.audio_channels * 2u);
                    uint32_t out_i = 0u;
                    for (uint32_t s = 0u; s < in_frames && out_i + 1u < ch_samples; ++s)
                    {
                        for (uint32_t c = 0u; c < hdr.audio_channels; ++c)
                        {
                            const int16_t v = src[s * hdr.audio_channels + c];
                            dst[out_i * hdr.audio_channels + c] = v;
                            dst[(out_i + 1u) * hdr.audio_channels + c] = v;
                        }
                        out_i += 2u;
                    }
                    if (out_i < ch_samples)
                    {
                        memset(dst + out_i * hdr.audio_channels, 0,
                               (size_t)(ch_samples - out_i) * hdr.audio_channels * 2u);
                    }
                    play_ptr = pcm_out;
                }
                else if (fh.audio_bytes < out_frame_bytes)
                {
                    memset(pcm_buf + fh.audio_bytes, 0, (size_t)(out_frame_bytes - fh.audio_bytes));
                }

                const int16_t* tail_src = (const int16_t*)play_ptr + (ch_samples - 1u) * hdr.audio_channels;
                for (uint32_t c = 0u; c < hdr.audio_channels && c < 2u; ++c)
                {
                    last_audio_samples[c] = tail_src[c];
                }

                // Flush PCM slot out of D-cache before handing pointer to asynchronous sceAudio DMA.
                sceKernelDcacheWritebackRange(play_ptr, (unsigned int)out_flush_bytes);

                const uint64_t frame_work_us = platform_time_us() - frame_work_t0;
                if (frame_work_us > max_work_us) max_work_us = frame_work_us;
                if (audio_submitted > 0u && audio_frame_us > 0ULL && frame_work_us >= audio_frame_us)
                {
                    ++audio_late;
                }

                // Master clock: sceAudioOutputPannedBlocking paces frames to exact hardware sample rate.
                // Rotating across kAudioSlots=3 keeps the currently playing DMA buffer untouched.
                int arc = sceAudioOutputPannedBlocking(audio_ch, PSP_AUDIO_VOLUME_MAX,
                                                       PSP_AUDIO_VOLUME_MAX, play_ptr);
                if (arc < 0) ++audio_errors;
                ++audio_submitted;
                audio_slot = (audio_slot + 1u) % kAudioSlots;
            }
            else
            {
                const uint64_t frame_work_us = platform_time_us() - frame_work_t0;
                if (frame_work_us > max_work_us) max_work_us = frame_work_us;
                const uint64_t elapsed_us = platform_time_us() - t_start;
                if (elapsed_us < (uint64_t)fh.pts_us)
                {
                    const uint64_t wait_us = (uint64_t)fh.pts_us - elapsed_us;
                    if (wait_us < 200000ULL) sceKernelDelayThread((SceUInt)wait_us);
                }
            }
        }

        // Drain the final submitted PCM buffer into a 5.8 ms fade-out + silence before releasing
        // the channel, preventing tail truncation or an audible click on end/skip.
        if (audio_ch >= 0 && audio_submitted > 0u && !psp_port_exit_requested() && platform_running())
        {
            uint8_t* tail_ptr = (upsample_2x && out_slots[audio_slot])
                ? out_slots[audio_slot] : pcm_slots[audio_slot];
            if (tail_ptr)
            {
                const bool need_ramp = (last_audio_samples[0] != 0) || (last_audio_samples[1] != 0);
                psp_fmv_build_fadeout_pcm((int16_t*)tail_ptr, ch_samples, hdr.audio_channels,
                                          need_ramp ? last_audio_samples : NULL,
                                          kFadeOutSamples);
                sceKernelDcacheWritebackRange(tail_ptr, (unsigned int)out_flush_bytes);
                if (sceAudioOutputPannedBlocking(audio_ch, PSP_AUDIO_VOLUME_MAX,
                                                 PSP_AUDIO_VOLUME_MAX, tail_ptr) >= 0 && need_ramp)
                {
                    // Allow the 256-sample (~5.8 ms) ramp to finish before tearing down the channel.
                    sceKernelDelayThread(8000u);
                }
            }
        }

        const uint32_t wall_ms = (uint32_t)((platform_time_us() - t_start) / 1000ULL);
        platform_log("iFMVPlay: finished '%s' (decoded=%u/%u dec_err=%u aud_err=%u aud_late=%u skip=0x%X wall_ms=%u read_ms=%u dec_ms=%u blit_ms=%u max_work_ms=%u)",
                     resolved, (unsigned)decoded_frames, (unsigned)hdr.frame_count,
                     (unsigned)decode_errors, (unsigned)audio_errors, (unsigned)audio_late,
                     (unsigned)ret_mask, (unsigned)wall_ms, (unsigned)(reader.read_us / 1000ULL),
                     (unsigned)(dec_us / 1000ULL), (unsigned)(blit_us / 1000ULL),
                     (unsigned)(max_work_us / 1000ULL));
        if (decode_errors > 0u)
        {
            platform_log("iFMVPlay: first sceJpeg error rc=0x%08X at frame=%u jpeg_bytes=%u",
                         (unsigned)first_dec_err, (unsigned)first_err_frame, (unsigned)first_err_bytes);
        }
    }

    if (audio_ch >= 0) sceAudioChRelease(audio_ch);
    platform_free(pcm_out_raw);
    platform_free(pcm_buf_raw);
    platform_free(rgba_buf_raw);
    platform_free(jpeg_buf_raw);
    reader.close();
    platform_ms_io_lock();
    sceIoClose(fd);
    platform_ms_io_unlock();

    if (jpeg_created) sceJpegDeleteMJpeg();
    if (jpeg_inited) sceJpegFinishMJpeg();
    if (avcodec_loaded) sceUtilityUnloadAvModule(PSP_AV_MODULE_AVCODEC);

    // Ensure 4 MiB eDRAM remained enabled after hardware avcodec/sceJpeg teardown.
    (void)psp_edram_verify_after_event("iFMVPlay");

    // Re-inject resident Media Engine worker after hardware avcodec/sceJpeg finishes.
    psp_audio_me_hold(false);
    const int me_after = psp_me_is_active();
    platform_log("iFMVPlay: ME state before=%d after=%d avcodec_unloaded=%d",
                 me_before, me_after, avcodec_loaded ? 1 : 0);
    return ret_mask;
}
