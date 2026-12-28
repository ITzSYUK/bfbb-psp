#ifndef PSP_AUDIO_ME_JOB_H
#define PSP_AUDIO_ME_JOB_H

#include "psp_adpcm.h"
#include <stddef.h>
#include <stdint.h>

// Pure integer, syscall-free, libc-free PS-ADPCM mixer kernel.
// Runs identically on the PSP Media Engine (second 333 MHz MIPS core via MIST),
// on the main Allegrex CPU fallback (PPSSPP / me-off.txt), and in host ASan/UBSan tests.

enum
{
    PSP_AUDIO_ME_VOICES = 16,
    PSP_AUDIO_ME_MIX_FRAMES = 1024,
    PSP_AUDIO_ME_OUT_FRAMES = 2048,
    PSP_AUDIO_ME_MAGIC = 0x4D454155u // 'MEAU'
};

struct PspAudioMeVoice
{
    const unsigned char* data_ptr;
    uint32_t data_base_cursor;
    uint32_t data_len;
    uint32_t start;
    uint32_t size;
    uint32_t cursor;
    uint32_t loop_cursor;
    int32_t h1;
    int32_t h2;
    int32_t loop_h1;
    int32_t loop_h2;
    int32_t left;
    int32_t right;
    uint32_t step;
    uint32_t pcmpos;
    uint32_t phase;
    uint32_t first_error_offset;
    uint8_t first_error_b0;
    uint8_t first_error_b1;
    uint8_t run;
    uint8_t active;
    uint8_t loop;
    uint8_t end;
    uint8_t had_error;
    uint8_t first_decoded;
    uint8_t need_io_fallback;
    uint8_t data_immutable;
    int16_t pcm[28];
};

struct PspAudioMeJob
{
    uint32_t magic;
    uint32_t seq;
    uint32_t done_seq;
    int32_t voice_count;
    int16_t* out_pcm;
    int32_t out_peak;
    int32_t out_audible;
    volatile uint32_t* done_flag_uncached;
    PspAudioMeVoice voices[PSP_AUDIO_ME_VOICES];
    int32_t mix_buf[PSP_AUDIO_ME_MIX_FRAMES * 2] __attribute__((aligned(64)));
} __attribute__((aligned(64)));

// Upper bound on compressed PS-ADPCM bytes needed by one voice to mix `mix_frames` samples.
static inline uint32_t psp_audio_me_bytes_needed(uint32_t step, uint32_t pcmpos,
                                                 uint32_t phase, int mix_frames)
{
    if (mix_frames <= 0) return 0u;
    const uint64_t total_steps = (uint64_t)(uint32_t)mix_frames * (uint64_t)step + (uint64_t)phase;
    const uint32_t samples_needed = (uint32_t)(total_steps >> 16) + 1u;
    const uint32_t avail_pcm = pcmpos < 28u ? (28u - pcmpos) : 0u;
    const uint32_t rem_samples = samples_needed > avail_pcm ? (samples_needed - avail_pcm) : 0u;
    const uint32_t frames_needed = (rem_samples + 27u) / 28u + 1u;
    return frames_needed * 16u;
}

static inline bool psp_audio_me_decode_frame(PspAudioMeVoice& v)
{
    if (v.end || v.cursor + 16u > v.size)
    {
        if (!v.loop)
        {
            v.active = 0;
            return false;
        }
        v.cursor = v.loop_cursor;
        v.h1 = v.loop_h1;
        v.h2 = v.loop_h2;
        v.end = 0;
    }
    if (!v.data_ptr || v.cursor < v.data_base_cursor)
    {
        v.need_io_fallback = 1;
        return false;
    }
    const uint32_t rel = v.cursor - v.data_base_cursor;
    if (rel + 16u > v.data_len)
    {
        v.need_io_fallback = 1;
        return false;
    }
    const unsigned char* p = v.data_ptr + rel;
    if (p[1] & 4u)
    {
        v.loop_cursor = v.cursor;
        v.loop_h1 = v.h1;
        v.loop_h2 = v.h2;
    }
    psp_audio::Adpcm dec;
    dec.h1 = v.h1;
    dec.h2 = v.h2;
    if (!dec.decode(p, v.pcm))
    {
        if (!v.had_error)
        {
            v.had_error = 1;
            v.first_error_offset = v.start + v.cursor;
            v.first_error_b0 = p[0];
            v.first_error_b1 = p[1];
        }
        v.active = 0;
        return false;
    }
    v.h1 = dec.h1;
    v.h2 = dec.h2;
    if (p[1] & 1u)
    {
        v.end = 1;
        if ((p[1] & 7u) == 3u) v.loop = 1;
    }
    v.cursor += 16u;
    v.pcmpos = 0u;
    v.first_decoded = 1;
    return true;
}

static inline void psp_audio_me_mix_voice(PspAudioMeVoice& v, int32_t* mix_buf)
{
    const int left = v.left;
    const int right = v.right;
    const uint32_t step = v.step;

    if (step == 65536u && v.phase == 0u)
    {
        int i = 0;
        while (i < PSP_AUDIO_ME_MIX_FRAMES)
        {
            if (v.pcmpos >= 28u)
            {
                if (!psp_audio_me_decode_frame(v)) break;
            }
            int avail = 28 - (int)v.pcmpos;
            int rem = PSP_AUDIO_ME_MIX_FRAMES - i;
            int chunk = avail < rem ? avail : rem;
            const int16_t* src = v.pcm + v.pcmpos;
            if (left != 0 || right != 0)
            {
                int32_t* dst = mix_buf + (i << 1);
                for (int k = 0; k < chunk; ++k)
                {
                    int s = src[k];
                    dst[0] += (s * left) >> 15;
                    dst[1] += (s * right) >> 15;
                    dst += 2;
                }
            }
            v.pcmpos += (uint32_t)chunk;
            i += chunk;
        }
        return;
    }

    if (step == 131072u && v.phase == 0u && (v.pcmpos & 1u) == 0u)
    {
        int i = 0;
        while (i < PSP_AUDIO_ME_MIX_FRAMES)
        {
            if (v.pcmpos >= 28u)
            {
                if (!psp_audio_me_decode_frame(v)) break;
            }
            int pairs = (28 - (int)v.pcmpos) >> 1;
            int rem = PSP_AUDIO_ME_MIX_FRAMES - i;
            int chunk = pairs < rem ? pairs : rem;
            const int16_t* src = v.pcm + v.pcmpos;
            if (left != 0 || right != 0)
            {
                int32_t* dst = mix_buf + (i << 1);
                for (int k = 0; k < chunk; ++k)
                {
                    int s = (src[0] + src[1]) >> 1;
                    dst[0] += (s * left) >> 15;
                    dst[1] += (s * right) >> 15;
                    src += 2;
                    dst += 2;
                }
            }
            v.pcmpos += (uint32_t)(chunk << 1);
            i += chunk;
        }
        return;
    }

    uint32_t phase = v.phase;
    uint32_t pcmpos = v.pcmpos;
    int32_t* dst = mix_buf;
    for (int i = 0; i < PSP_AUDIO_ME_MIX_FRAMES; ++i)
    {
        if (pcmpos >= 28u)
        {
            v.pcmpos = pcmpos;
            if (!psp_audio_me_decode_frame(v)) break;
            pcmpos = v.pcmpos;
        }
        if (left != 0 || right != 0)
        {
            int s = v.pcm[pcmpos];
            dst[0] += (s * left) >> 15;
            dst[1] += (s * right) >> 15;
        }
        dst += 2;
        phase += step;
        while (phase >= 65536u)
        {
            phase -= 65536u;
            ++pcmpos;
            if (pcmpos >= 28u)
            {
                v.pcmpos = pcmpos;
                if (!psp_audio_me_decode_frame(v))
                {
                    v.phase = phase;
                    return;
                }
                pcmpos = v.pcmpos;
            }
        }
    }
    v.phase = phase;
    v.pcmpos = pcmpos;
}

// Pure integer block execution: zero syscalls, zero libc, zero float.
#if defined(__GNUC__) && !defined(__clang__)
__attribute__((optimize("no-tree-loop-distribute-patterns")))
#endif
static inline void psp_audio_me_execute_job(PspAudioMeJob* job)
{
    if (!job || job->magic != (uint32_t)PSP_AUDIO_ME_MAGIC || !job->out_pcm) return;

    int32_t* const mix_buf = job->mix_buf;
    for (int i = 0; i < PSP_AUDIO_ME_MIX_FRAMES * 2; ++i)
    {
        mix_buf[i] = 0;
    }

    int vc = job->voice_count;
    if (vc > PSP_AUDIO_ME_VOICES) vc = PSP_AUDIO_ME_VOICES;
    for (int c = 0; c < vc; ++c)
    {
        PspAudioMeVoice& v = job->voices[c];
        if (!v.run || !v.active) continue;
        psp_audio_me_mix_voice(v, mix_buf);
    }

    int audible = 0;
    int peak = 0;
    int cur_l = mix_buf[0];
    if (cur_l < -32768) cur_l = -32768;
    else if (cur_l > 32767) cur_l = 32767;
    int cur_r = mix_buf[1];
    if (cur_r < -32768) cur_r = -32768;
    else if (cur_r > 32767) cur_r = 32767;

    int16_t* outp = job->out_pcm;
    for (int i = 0; i < PSP_AUDIO_ME_MIX_FRAMES; ++i)
    {
        int next_l = cur_l;
        int next_r = cur_r;
        if (i + 1 < PSP_AUDIO_ME_MIX_FRAMES)
        {
            next_l = mix_buf[(i + 1) * 2];
            if (next_l < -32768) next_l = -32768;
            else if (next_l > 32767) next_l = 32767;
            next_r = mix_buf[(i + 1) * 2 + 1];
            if (next_r < -32768) next_r = -32768;
            else if (next_r > 32767) next_r = 32767;
        }
        outp[0] = (int16_t)cur_l;
        outp[1] = (int16_t)cur_r;
        outp[2] = (int16_t)((cur_l + next_l) >> 1);
        outp[3] = (int16_t)((cur_r + next_r) >> 1);
        outp += 4;
        int ml = cur_l < 0 ? -cur_l : cur_l;
        int mr = cur_r < 0 ? -cur_r : cur_r;
        if (ml > peak) peak = ml;
        if (mr > peak) peak = mr;
        if ((cur_l | cur_r) != 0) audible = 1;
        cur_l = next_l;
        cur_r = next_r;
    }

    job->out_peak = peak;
    job->out_audible = audible;
    job->done_seq = job->seq;
}

#endif
