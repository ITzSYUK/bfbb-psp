#include "psp_audio.h"
#include "psp_adpcm.h"
#include "psp_audio_me_job.h"
#include "psp_me_mist.h"
extern "C" {
#include "platform.h"
}
#include <pspkernel.h>
#include <pspaudio.h>
#include <pspiofilemgr.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <math.h>
#include <unistd.h>

namespace
{
const unsigned output_rate = 44100;
const unsigned mix_rate = 22050;
const int output_frames = 2048;
const int mix_frames = output_frames / 2;
// GL01 combat can overlap ambience/music, robot hit + shrapnel explosion and
// several shiny pickup/attack cues. Eight channels truncated the combat cues.
const int voice_limit = 16;
const int archive_limit = 8;
const int sfx_cache_limit = 48;
const unsigned sfx_cache_max_item = 65536;
const unsigned sfx_cache_slab_bytes = 512 * 1024;
const int stream_buf_limit = 2;
const unsigned stream_buf_bytes = 65536;
const unsigned stream_refill_low_water = 32768;
const unsigned stream_refill_chunk = 32768;

struct ArchiveFile
{
    int fd;
    unsigned pos;
    char path[512];
};

struct SlotCmd
{
    bool active, paused, loop, protected_voice;
    int file_id;
    unsigned gen, start, size;
    int left, right;
    unsigned step;
    unsigned priority, started;
    uint64_t requested_us;
};

struct Channel
{
    bool active, loop, end;
    int slot, file_id, stream_buf_idx;
    unsigned gen;
    uint64_t requested_us;
    bool first_pending;
    unsigned start, size, cursor, loop_cursor;
    unsigned buffered, readpos, pcmpos, phase;
    psp_audio::Adpcm decoder, loop_decoder;
    const unsigned char* mem_data;
    unsigned char* buf_ptr;
    unsigned buf_cap;
    unsigned char compressed[16384] __attribute__((aligned(64)));
    int16_t pcm[28];
};

struct SfxCacheEntry
{
    bool used;
    bool reserved; // unpublished worker write; never returned to the mixer
    bool vag_loop;
    int file_id;
    unsigned offset, size, slab_off;
};

ArchiveFile archives[archive_limit];
SlotCmd slots[64];
volatile bool slot_active[64];
Channel channels[voice_limit] __attribute__((aligned(64)));
SfxCacheEntry sfx_cache[sfx_cache_limit];
unsigned char* sfx_slab_raw;
unsigned char* sfx_slab;
unsigned sfx_slab_used;
unsigned char* stream_bufs_raw;
unsigned char* stream_bufs;
bool stream_buf_in_use[stream_buf_limit];
PspAudioMeJob me_job __attribute__((aligned(64)));
uint32_t me_job_seq;
// Dedicated SC-side mix buffer so CPU fallback never leaves dirty lines in me_job.mix_buf while ME uses it.
int mix_buf[mix_frames * 2] __attribute__((aligned(64)));
short output[2][output_frames * 2] __attribute__((aligned(64)));
char cached_cwd[256];

// Lock order (strict, deadlock-free): io_sema (outer) -> cmd_sema (inner).
// Normal per-frame game calls only ever touch cmd_sema (~microseconds) and never wait on Memory Stick I/O.
SceUID cmd_sema = -1, io_sema = -1, thread = -1;
int audio_channel = -1;
volatile bool running;
volatile int me_hold_requested = 0;
volatile int me_in_flight = 0;
volatile int me_resuming = 0;
bool suspended;
unsigned played, rejected, stolen, errors, blocks, nonzero;
unsigned peak_voices;
unsigned resume_seen, output_recoveries, resume_recoveries;
unsigned archive_opens, io_reads, cache_hits;
unsigned cache_misses, cache_fallback, sfx_slab_peak;
unsigned first_ready_count, first_ready_max_us;
uint64_t first_ready_total_us;
uint64_t total_mix_us, total_io_us;
unsigned max_block_us, slow_blocks, ms_busy_defers;
int peak;
FILE* capture;
bool sound_trace;
unsigned capture_bytes;

void cmd_lock() { sceKernelWaitSema(cmd_sema, 1, NULL); }
void cmd_unlock() { sceKernelSignalSema(cmd_sema, 1); }
void io_lock() { sceKernelWaitSema(io_sema, 1, NULL); }
void io_unlock() { sceKernelSignalSema(io_sema, 1); }

void reset_channel(Channel& ch)
{
    if (ch.stream_buf_idx >= 0 && ch.stream_buf_idx < stream_buf_limit)
    {
        stream_buf_in_use[ch.stream_buf_idx] = false;
    }
    ch.active = false;
    ch.loop = false;
    ch.end = false;
    ch.slot = -1;
    ch.file_id = -1;
    ch.stream_buf_idx = -1;
    ch.gen = 0;
    ch.start = ch.size = ch.cursor = ch.loop_cursor = 0;
    ch.buffered = ch.readpos = ch.phase = 0;
    ch.pcmpos = 28;
    ch.mem_data = NULL;
    ch.buf_ptr = ch.compressed;
    ch.buf_cap = (unsigned)sizeof(ch.compressed);
    ch.first_pending = false;
    ch.decoder.reset();
    ch.loop_decoder.reset();
}

void reset_sfx_cache()
{
    memset(sfx_cache, 0, sizeof(sfx_cache));
    sfx_slab_used = 0;
}

bool detect_vag_loop(const unsigned char* data, unsigned size)
{
    if (!data || size < 16U) return false;
    for (unsigned off = 0; off + 16U <= size; off += 16U)
    {
        if (data[off + 1] & 1U)
        {
            return (data[off + 1] & 7U) == 3U;
        }
    }
    return false;
}

int find_sfx_cache_index(int file_id, unsigned offset, unsigned size)
{
    if (!sfx_slab) return -1;
    for (int i = 0; i < sfx_cache_limit; ++i)
    {
        if (sfx_cache[i].used && sfx_cache[i].file_id == file_id &&
            sfx_cache[i].offset == offset && sfx_cache[i].size == size)
        {
            return i;
        }
    }
    return -1;
}

int lookup_sfx_cache_index(int file_id, unsigned offset, unsigned size)
{
    int idx = find_sfx_cache_index(file_id, offset, size);
    if (idx >= 0) { ++cache_hits; return idx; }
    ++cache_misses;
    return -1;
}

int store_sfx_cache_index(int file_id, unsigned offset, unsigned size, const unsigned char* data)
{
    if (!sfx_slab) { ++cache_fallback; return -1; }
    const unsigned stride = (size + 63U) & ~63U;
    if (size == 0 || size > sfx_cache_max_item || sfx_slab_used + stride > sfx_cache_slab_bytes) { ++cache_fallback; return -1; }
    for (int i = 0; i < sfx_cache_limit; ++i)
    {
        if (!sfx_cache[i].used && !sfx_cache[i].reserved)
        {
            unsigned off = sfx_slab_used;
            if (data != sfx_slab + off) memcpy(sfx_slab + off, data, size);
#ifdef __PSP__
            sceKernelDcacheWritebackRange(sfx_slab + off, stride);
#endif
            sfx_slab_used += stride;
            if (sfx_slab_used > sfx_slab_peak) sfx_slab_peak = sfx_slab_used;
            sfx_cache[i].used = true;
            sfx_cache[i].vag_loop = detect_vag_loop(sfx_slab + off, size);
            sfx_cache[i].file_id = file_id;
            sfx_cache[i].offset = offset;
            sfx_cache[i].size = size;
            sfx_cache[i].slab_off = off;
            return i;
        }
    }
    ++cache_fallback;
    return -1;
}

// io_sema is held; publish the replacement FD under cmd_sema, but never perform
// Memory Stick I/O while holding the command lock used by the game thread.
bool reopen_archive(int file_id)
{
    ArchiveFile& af = archives[file_id];
    cmd_lock();
    if (af.fd < 0 || !af.path[0]) { cmd_unlock(); return false; }
    int old_fd = af.fd;
    char path[512];
    snprintf(path, sizeof(path), "%s", af.path);
    cmd_unlock();
    int fd = -1;
    for (unsigned attempt = 0; attempt < 8u; ++attempt)
    {
        if (platform_power_suspended() || !running) return false;
        platform_ms_io_lock();
        fd = sceIoOpen(path, PSP_O_RDONLY, 0);
        platform_ms_io_unlock();
        if (fd >= 0) break;
        if (attempt == 0u)
        {
            if (!platform_wait_ms_ready(2500u)) return false;
        }
#ifdef __PSP__
        else sceKernelDelayThread(100000u);
#endif
    }
    if (fd < 0) return false;
    ++archive_opens;
    cmd_lock();
    af.fd = fd;
    af.pos = 0xFFFFFFFFU;
    cmd_unlock();
    // Firmware may have invalidated old_fd during sleep and reused its number
    // for the new open. Closing it then would close the freshly restored file.
    if (fd != old_fd)
    {
        platform_ms_io_lock();
        sceIoClose(old_fd);
        platform_ms_io_unlock();
    }
    return true;
}

bool read_archive(int file_id, unsigned offset, unsigned char* dst, unsigned n, unsigned& got_out)
{
    got_out = 0;
    if (file_id < 0 || file_id >= archive_limit) return false;
    ArchiveFile& af = archives[file_id];
    if (af.fd < 0) return false;
    uint64_t t0 = platform_time_us();
    for (unsigned attempt = 0; attempt < 2; ++attempt)
    {
        platform_ms_io_lock();
        bool seek_ok = true;
        if (af.pos != offset)
        {
            seek_ok = sceIoLseek32(af.fd, offset, PSP_SEEK_SET) >= 0;
        }
        int got = -1;
        if (seek_ok)
        {
            af.pos = offset;
            got = platform_ms_read_chunked(af.fd, dst, n);
            ++io_reads;
            if (got > 0 && !(got & 15))
            {
                af.pos += (unsigned)got;
                got_out = (unsigned)got;
                platform_ms_io_unlock();
                total_io_us += platform_time_us() - t0;
                return true;
            }
        }
        platform_ms_io_unlock();
        af.pos = 0xFFFFFFFFU;
        if (attempt || !reopen_archive(file_id)) break;
    }
    total_io_us += platform_time_us() - t0;
    ++errors;
    return false;
}

enum CacheLoadRes { CacheSkipped = 0, CacheReady = 1, CacheFailed = 2 };

// Load any <=64 KiB SFX directly into sfx_slab on first read so concurrent copies
// (e.g. DB02 14x flies_loop / ElecArc_loop / Cow_roll_loop / DB_amb_loop) share
// one RAM copy with zero repeated Memory Stick seeks and full ME execution.
CacheLoadRes load_channel_to_sfx_cache(Channel& ch)
{
    if (ch.mem_data) return CacheReady;
    if (ch.cursor != 0 || ch.size == 0 || ch.size > sfx_cache_max_item || !sfx_slab)
        return CacheSkipped;

    int existing = find_sfx_cache_index(ch.file_id, ch.start, ch.size);
    if (existing >= 0)
    {
        ++cache_hits;
        ch.mem_data = sfx_slab + sfx_cache[existing].slab_off;
        ch.buffered = ch.size;
        ch.readpos = 0;
        if (sfx_cache[existing].vag_loop) ch.loop = true;
        return CacheReady;
    }

    const unsigned stride = (ch.size + 63U) & ~63U;
    if (sfx_slab_used + stride > sfx_cache_slab_bytes)
    {
        ++cache_fallback;
        return CacheSkipped;
    }
    int free_slot = -1;
    for (int i = 0; i < sfx_cache_limit; ++i)
    {
        if (!sfx_cache[i].used && !sfx_cache[i].reserved) { free_slot = i; break; }
    }
    if (free_slot < 0)
    {
        ++cache_fallback;
        return CacheSkipped;
    }

    unsigned off = sfx_slab_used;
    unsigned got = 0;
    if (!read_archive(ch.file_id, ch.start, sfx_slab + off, ch.size, got))
    {
        ch.active = false;
        return CacheFailed;
    }
    if (got == ch.size)
    {
        int idx = store_sfx_cache_index(ch.file_id, ch.start, ch.size, sfx_slab + off);
        if (idx >= 0)
        {
            ch.mem_data = sfx_slab + sfx_cache[idx].slab_off;
            ch.buffered = ch.size;
            ch.readpos = 0;
            if (sfx_cache[idx].vag_loop) ch.loop = true;
            return CacheReady;
        }
    }
    unsigned copy_n = got < ch.buf_cap ? got : ch.buf_cap;
    copy_n &= ~15U;
    if (copy_n >= 16U)
    {
        memcpy(ch.buf_ptr, sfx_slab + off, copy_n);
        ch.buffered = copy_n;
        ch.readpos = 0;
    }
    return CacheSkipped;
}

// Non-blocking opportunistic refill for 64 KiB music/dialogue streams when the
// buffer drops below 32 KiB (~1.30 s @ 44.1 kHz). If FrameWriter or FileAsync
// currently holds platform_ms_io_lock(), defer cleanly to the next 46 ms block
// instead of stalling bfbb_audio past its DMA deadline.
void try_opportunistic_stream_refill(Channel& ch)
{
    if (ch.mem_data || !ch.active || ch.end || ch.buf_cap < stream_buf_bytes) return;
    if (ch.file_id < 0 || ch.file_id >= archive_limit) return;
    ArchiveFile& af = archives[ch.file_id];
    if (af.fd < 0) return;

    unsigned avail = ch.buffered > ch.readpos ? (ch.buffered - ch.readpos) : 0;
    unsigned file_rem = ch.size > ch.cursor ? (ch.size - ch.cursor) : 0;
    if (avail >= stream_refill_low_water || avail >= file_rem) return;

    unsigned space = ch.buf_cap - avail;
    unsigned rem_to_read = file_rem - avail;
    unsigned want = rem_to_read < space ? rem_to_read : space;
    if (want > stream_refill_chunk) want = stream_refill_chunk;
    want &= ~15U;
    if (want < 16U) return;

    if (!platform_ms_io_trylock())
    {
        ++ms_busy_defers;
        return;
    }

    uint64_t t0 = platform_time_us();
    if (avail > 0 && ch.readpos > 0)
    {
        memmove(ch.buf_ptr, ch.buf_ptr + ch.readpos, avail);
    }
    ch.readpos = 0;
    ch.buffered = avail;

    unsigned offset = ch.start + ch.cursor + avail;
    bool seek_ok = true;
    if (af.pos != offset)
    {
        seek_ok = sceIoLseek32(af.fd, offset, PSP_SEEK_SET) >= 0;
    }
    int got = -1;
    if (seek_ok)
    {
        af.pos = offset;
        got = platform_ms_read_chunked(af.fd, ch.buf_ptr + avail, want);
        ++io_reads;
        if (got > 0 && !(got & 15))
        {
            af.pos += (unsigned)got;
            ch.buffered += (unsigned)got;
        }
        else
        {
            af.pos = 0xFFFFFFFFU;
        }
    }
    else
    {
        af.pos = 0xFFFFFFFFU;
    }
    platform_ms_io_unlock();
    total_io_us += platform_time_us() - t0;
}

bool decode_frame(Channel& ch)
{
    if (ch.end || ch.cursor + 16 > ch.size)
    {
        if (!ch.loop)
        {
            if (sound_trace) platform_log("AudioTrace: end slot=%d gen=%u cursor=%u size=%u", ch.slot, ch.gen, ch.cursor, ch.size);
            ch.active = false;
            return false;
        }
        ch.cursor = ch.loop_cursor;
        ch.decoder = ch.loop_decoder;
        ch.end = false;
        if (ch.mem_data)
        {
            ch.readpos = ch.cursor;
            ch.buffered = ch.size;
        }
        else
        {
            ch.buffered = 0;
            ch.readpos = 0;
        }
    }
    const unsigned char* p = NULL;
    if (ch.mem_data)
    {
        if (ch.readpos + 16 > ch.size) { ch.active = false; return false; }
        p = ch.mem_data + ch.readpos;
    }
    else
    {
        if (ch.readpos + 16 > ch.buffered)
        {
            CacheLoadRes cres = load_channel_to_sfx_cache(ch);
            if (cres == CacheFailed) return false;
            if (cres == CacheReady)
            {
                p = ch.mem_data + ch.readpos;
            }
            else if (ch.readpos + 16 > ch.buffered)
            {
                unsigned rem = ch.size - ch.cursor;
                unsigned want = rem > ch.buf_cap ? ch.buf_cap : rem;
                unsigned got = 0;
                if (!read_archive(ch.file_id, ch.start + ch.cursor, ch.buf_ptr, want, got))
                {
                    ch.active = false;
                    return false;
                }
                ch.buffered = got;
                ch.readpos = 0;
            }
        }
        if (!p) p = (ch.mem_data ? ch.mem_data : ch.buf_ptr) + ch.readpos;
    }
    if (p[1] & 4)
    {
        ch.loop_cursor = ch.cursor;
        ch.loop_decoder = ch.decoder;
    }
    if (!ch.decoder.decode(p, ch.pcm))
    {
        if (errors < 8) platform_log("Audio: invalid ADPCM offset=%u frame=%02X/%02X", ch.start + ch.cursor, p[0], p[1]);
        ++errors;
        ch.active = false;
        return false;
    }
    if (p[1] & 1)
    {
        ch.end = true;
        // PS2 SPU2 VAG flag 0x03 (loop-end + repeat, excluding 0x07 stop+mute)
        // loops in hardware even when xSndPlay() passes flags without 0x8000
        // (e.g. Xylo_sneaky_loop, SB_slip_idle_loop, SC_heli_loop, Jellyfish_zap_loop).
        if ((p[1] & 7) == 3) ch.loop = true;
    }
    ch.readpos += 16;
    ch.cursor += 16;
    ch.pcmpos = 0;
    if (ch.first_pending) {
        unsigned delay = (unsigned)(platform_time_us() - ch.requested_us);
        ++first_ready_count; first_ready_total_us += delay;
        if (delay > first_ready_max_us) first_ready_max_us = delay;
        ch.first_pending = false;
    }
    return true;
}

void bind_channel(Channel& ch, int slot_idx, const SlotCmd& cmd)
{
    reset_channel(ch);
    ch.active = true;
    ch.slot = slot_idx;
    ch.file_id = cmd.file_id;
    ch.gen = cmd.gen;
    ch.requested_us = cmd.requested_us;
    ch.first_pending = true;
    ch.start = cmd.start;
    ch.size = cmd.size;
    ch.loop = cmd.loop;
    if (cmd.size <= sfx_cache_max_item)
    {
        int idx = lookup_sfx_cache_index(cmd.file_id, cmd.start, cmd.size);
        if (idx >= 0)
        {
            ch.mem_data = sfx_slab + sfx_cache[idx].slab_off;
            ch.buffered = cmd.size;
            ch.readpos = 0;
            if (sfx_cache[idx].vag_loop) ch.loop = true;
        }
    }
    else if (stream_bufs)
    {
        for (int i = 0; i < stream_buf_limit; ++i)
        {
            if (!stream_buf_in_use[i])
            {
                stream_buf_in_use[i] = true;
                ch.stream_buf_idx = i;
                ch.buf_ptr = stream_bufs + (size_t)i * stream_buf_bytes;
                ch.buf_cap = stream_buf_bytes;
                break;
            }
        }
    }
}

void mix_channel(Channel& ch, int left, int right, unsigned step)
{
    if (step == 65536U && ch.phase == 0)
    {
        // Fast 1:1 path (22050 Hz SFX at 22050 Hz mix_rate): zero resampling overhead.
        int i = 0;
        while (i < mix_frames)
        {
            if (ch.pcmpos >= 28)
            {
                if (!decode_frame(ch)) break;
            }
            int avail = 28 - (int)ch.pcmpos;
            int rem = mix_frames - i;
            int chunk = avail < rem ? avail : rem;
            const int16_t* src = ch.pcm + ch.pcmpos;
            if (left != 0 || right != 0)
            {
                int* dst = mix_buf + (i << 1);
                for (int k = 0; k < chunk; ++k)
                {
                    int s = src[k];
                    dst[0] += (s * left) >> 15;
                    dst[1] += (s * right) >> 15;
                    dst += 2;
                }
            }
            ch.pcmpos += (unsigned)chunk;
            i += chunk;
        }
        return;
    }

    if (step == 131072U && ch.phase == 0 && (ch.pcmpos & 1U) == 0)
    {
        // Fast 2:1 path (44100 Hz music & dialogue mixed at 22050 Hz): box-filter pairs.
        int i = 0;
        while (i < mix_frames)
        {
            if (ch.pcmpos >= 28)
            {
                if (!decode_frame(ch)) break;
            }
            int pairs = (28 - (int)ch.pcmpos) >> 1;
            int rem = mix_frames - i;
            int chunk = pairs < rem ? pairs : rem;
            const int16_t* src = ch.pcm + ch.pcmpos;
            if (left != 0 || right != 0)
            {
                int* dst = mix_buf + (i << 1);
                for (int k = 0; k < chunk; ++k)
                {
                    int s = (src[0] + src[1]) >> 1;
                    dst[0] += (s * left) >> 15;
                    dst[1] += (s * right) >> 15;
                    src += 2;
                    dst += 2;
                }
            }
            ch.pcmpos += (unsigned)(chunk << 1);
            i += chunk;
        }
        return;
    }

    // General pitch/rate resampler with register-hoisted state.
    unsigned phase = ch.phase;
    unsigned pcmpos = ch.pcmpos;
    int* dst = mix_buf;
    for (int i = 0; i < mix_frames; ++i)
    {
        if (pcmpos >= 28)
        {
            ch.pcmpos = pcmpos;
            if (!decode_frame(ch)) break;
            pcmpos = ch.pcmpos;
        }
        if (left != 0 || right != 0)
        {
            int s = ch.pcm[pcmpos];
            dst[0] += (s * left) >> 15;
            dst[1] += (s * right) >> 15;
        }
        dst += 2;
        phase += step;
        while (phase >= 65536U)
        {
            phase -= 65536U;
            ++pcmpos;
            if (pcmpos >= 28)
            {
                ch.pcmpos = pcmpos;
                if (!decode_frame(ch)) { ch.phase = phase; return; }
                pcmpos = ch.pcmpos;
            }
        }
    }
    ch.phase = phase;
    ch.pcmpos = pcmpos;
}

void restore_after_resume()
{
    // Keep logical voices, decoder history, cursor and SFX cache. Reopen cached
    // archives because fatms descriptors may no longer be valid after sleep.
    platform_wait_ms_ready(2500u);
    io_lock();
    for (int i = 0; i < archive_limit; ++i)
        if (archives[i].fd >= 0 && !reopen_archive(i)) ++errors;
    io_unlock();
    if (audio_channel >= 0) sceAudioChRelease(audio_channel);
    audio_channel = -1;
    // Never reset/re-inject ME while iFMVPlay owns ME for hardware sceJpeg decode.
    me_resuming = 1;
    __asm__ volatile("" ::: "memory");
    if (!me_hold_requested)
    {
        psp_me_on_resume();
    }
    __asm__ volatile("" ::: "memory");
    me_resuming = 0;
    ++resume_recoveries;
}

bool await_audio_ready()
{
    while (running && platform_power_suspended()) sceKernelDelayThread(10000);
    if (!running) return false;
    unsigned generation = platform_resume_generation();
    if (generation != resume_seen)
    {
        resume_seen = generation;
        restore_after_resume();
    }
    if (audio_channel < 0)
        audio_channel = sceAudioChReserve(PSP_AUDIO_NEXT_CHANNEL, output_frames, PSP_AUDIO_FORMAT_STEREO);
    if (audio_channel < 0) { sceKernelDelayThread(10000); return false; }
    return true;
}

void output_audio_block(short* dst)
{
    // Firmware can interrupt a blocking output during suspend. Retry this same
    // PCM block after recovery; never permanently kill the mixer on one error.
    while (running)
    {
        if (!await_audio_ready()) continue;
        int rc = sceAudioOutputPannedBlocking(audio_channel, PSP_AUDIO_VOLUME_MAX, PSP_AUDIO_VOLUME_MAX, dst);
        if (rc >= 0) return;
        if (output_recoveries < 8) platform_log("Audio: recovering output result=0x%08X", (unsigned)rc);
        ++output_recoveries;
        sceAudioChRelease(audio_channel);
        audio_channel = -1;
        sceKernelDelayThread(10000);
    }
}

// Ensure compressed ADPCM data for one full mix block is resident in RAM before ME runs.
// Returns false only for the rare boundary block where a long non-cached stream loops
// back before the start of its 16 KiB rolling window (handled by CPU fallback).
bool prefetch_channel_for_me(Channel& ch, unsigned step)
{
    if (ch.mem_data) return true;
    const unsigned need = psp_audio_me_bytes_needed(step, ch.pcmpos, ch.phase, mix_frames);
    if (ch.end || ch.cursor + 16U > ch.size)
    {
        if (!ch.loop) return true;
        ch.cursor = ch.loop_cursor;
        ch.decoder = ch.loop_decoder;
        ch.end = false;
        ch.buffered = 0;
        ch.readpos = 0;
    }
    if (ch.cursor == 0 && ch.size <= sfx_cache_max_item)
    {
        CacheLoadRes cres = load_channel_to_sfx_cache(ch);
        if (cres == CacheReady || cres == CacheFailed) return true;
    }
    unsigned avail = ch.buffered > ch.readpos ? (ch.buffered - ch.readpos) : 0;
    unsigned file_rem = ch.size > ch.cursor ? (ch.size - ch.cursor) : 0;
    if (avail < need && avail < file_rem)
    {
        if (avail > 0 && ch.readpos > 0)
        {
            memmove(ch.buf_ptr, ch.buf_ptr + ch.readpos, avail);
        }
        ch.readpos = 0;
        ch.buffered = avail;
        unsigned space = ch.buf_cap - avail;
        unsigned rem_to_read = file_rem - avail;
        unsigned want = rem_to_read < space ? rem_to_read : space;
        want &= ~15U;
        if (want >= 16U)
        {
            unsigned got = 0;
            if (!read_archive(ch.file_id, ch.start + ch.cursor + avail, ch.buf_ptr + avail, want, got))
            {
                ch.active = false;
                return true;
            }
            ch.buffered += got;
        }
    }
    else
    {
        try_opportunistic_stream_refill(ch);
    }
    unsigned base_cursor = ch.cursor - ch.readpos;
    if (ch.cursor + need > ch.size && base_cursor > 0U)
    {
        // End-of-stream block that may wrap to loop_cursor < base_cursor: let CPU stream it cleanly.
        return false;
    }
    return true;
}

int mixer(SceSize, void*)
{
    platform_fpu_thread_init(NULL, NULL);
    unsigned next = 0;
    struct ChanStep { bool run, protected_voice; int left, right; unsigned step; };
    while (running)
    {
        if (!await_audio_ready()) continue;
        short* dst = output[next++ & 1];

        io_lock();
        uint64_t t_mix0 = platform_time_us();
        uint64_t io_before = total_io_us;
        ChanStep steps[voice_limit];
        bool is_suspended = false;

        cmd_lock();
        is_suspended = suspended;
        bool slot_bound[64];
        memset(slot_bound, 0, sizeof(slot_bound));
        for (int c = 0; c < voice_limit; ++c)
        {
            steps[c].run = false;
            steps[c].protected_voice = false;
            Channel& ch = channels[c];
            if (!ch.active) continue;
            if (ch.slot < 0 || ch.slot >= 64 || !slots[ch.slot].active || slots[ch.slot].gen != ch.gen)
            {
                reset_channel(ch);
                continue;
            }
            slot_bound[ch.slot] = true;
            const SlotCmd& sc = slots[ch.slot];
            const bool silent_loop = !sc.protected_voice && (sc.loop || ch.loop) &&
                                     sc.left == 0 && sc.right == 0;
            if (!is_suspended && !sc.paused && !silent_loop)
            {
                steps[c].run = true;
                steps[c].protected_voice = sc.protected_voice;
                steps[c].left = sc.left;
                steps[c].right = sc.right;
                steps[c].step = sc.step;
            }
        }
        // Bind any newly started logical slots to free physical mixer channels.
        for (int s = 0; s < 64; ++s)
        {
            if (!slots[s].active || slot_bound[s]) continue;
            for (int c = 0; c < voice_limit; ++c)
            {
                if (!channels[c].active)
                {
                    bind_channel(channels[c], s, slots[s]);
                    slot_bound[s] = true;
                    const SlotCmd& sc = slots[s];
                    const bool silent_loop = !sc.protected_voice && (sc.loop || channels[c].loop) &&
                                             sc.left == 0 && sc.right == 0;
                    if (!is_suspended && !sc.paused && !silent_loop)
                    {
                        steps[c].run = true;
                        steps[c].protected_voice = sc.protected_voice;
                        steps[c].left = sc.left;
                        steps[c].right = sc.right;
                        steps[c].step = sc.step;
                    }
                    break;
                }
            }
        }
        cmd_unlock();

        int active_running = 0;
        for (int c = 0; c < voice_limit; ++c)
        {
            if (steps[c].run && channels[c].active) ++active_running;
        }

        bool ended[voice_limit];
        int ended_slot[voice_limit];
        unsigned ended_gen[voice_limit];
        int ended_count = 0;
        bool used_me = false;
        bool audible = false;

        if (!is_suspended && active_running > 0)
        {
            // Cache <=64 KiB SFX up front (deduplicating concurrent launches like DB02's 14x flies_loop)
            // and immediately sleep newly discovered silent VAG-looping 3D SFX without decoding.
            for (int c = 0; c < voice_limit; ++c)
            {
                if (!steps[c].run || !channels[c].active) continue;
                Channel& ch = channels[c];
                if (!ch.mem_data && ch.cursor == 0 && ch.size <= sfx_cache_max_item)
                {
                    int slot_idx = ch.slot;
                    unsigned gen = ch.gen;
                    CacheLoadRes cres = load_channel_to_sfx_cache(ch);
                    if (cres == CacheFailed || !ch.active)
                    {
                        ended[ended_count] = true;
                        ended_slot[ended_count] = slot_idx;
                        ended_gen[ended_count] = gen;
                        ++ended_count;
                        reset_channel(ch);
                        steps[c].run = false;
                        --active_running;
                        continue;
                    }
                    if (!steps[c].protected_voice && ch.loop &&
                        steps[c].left == 0 && steps[c].right == 0)
                    {
                        steps[c].run = false;
                        --active_running;
                    }
                }
            }
        }

        if (!is_suspended && active_running == 0)
        {
            memset(dst, 0, sizeof(output[0]));
            used_me = true;
        }
        else if (!is_suspended && !me_hold_requested && psp_me_is_active())
        {
            bool can_use_me = true;
            for (int c = 0; c < voice_limit; ++c)
            {
                if (!steps[c].run || !channels[c].active) continue;
                const int slot_idx = channels[c].slot;
                const unsigned gen = channels[c].gen;
                if (!prefetch_channel_for_me(channels[c], steps[c].step))
                {
                    can_use_me = false;
                }
                if (!channels[c].active)
                {
                    // C8: read_archive failure deactivated the channel before ME ran;
                    // retire the voice slot here so it cannot rebind and loop forever.
                    ended[ended_count] = true;
                    ended_slot[ended_count] = slot_idx;
                    ended_gen[ended_count] = gen;
                    ++ended_count;
                    reset_channel(channels[c]);
                    steps[c].run = false;
                }
            }
            if (can_use_me)
            {
                me_job.magic = (uint32_t)PSP_AUDIO_ME_MAGIC;
                me_job.seq = ++me_job_seq;
                me_job.done_seq = 0u;
                me_job.voice_count = voice_limit;
                me_job.out_pcm = dst;
                me_job.out_peak = 0;
                me_job.out_audible = 0;
                for (int c = 0; c < voice_limit; ++c)
                {
                    PspAudioMeVoice& v = me_job.voices[c];
                    const Channel& ch = channels[c];
                    v.run = (uint8_t)((steps[c].run && ch.active) ? 1 : 0);
                    v.active = (uint8_t)(ch.active ? 1 : 0);
                    v.had_error = 0;
                    v.first_decoded = 0;
                    v.need_io_fallback = 0;
                    if (!v.run)
                    {
                        v.data_ptr = NULL;
                        v.data_len = 0;
                        continue;
                    }
                    if (ch.mem_data)
                    {
                        v.data_ptr = ch.mem_data;
                        v.data_base_cursor = 0u;
                        v.data_len = ch.size;
                        v.data_immutable = 1u;
                    }
                    else
                    {
                        v.data_ptr = ch.buf_ptr;
                        v.data_base_cursor = ch.cursor - ch.readpos;
                        v.data_len = ch.buffered;
                        v.data_immutable = 0u;
                    }
                    v.start = ch.start;
                    v.size = ch.size;
                    v.cursor = ch.cursor;
                    v.loop_cursor = ch.loop_cursor;
                    v.h1 = ch.decoder.h1;
                    v.h2 = ch.decoder.h2;
                    v.loop_h1 = ch.loop_decoder.h1;
                    v.loop_h2 = ch.loop_decoder.h2;
                    v.left = steps[c].left;
                    v.right = steps[c].right;
                    v.step = steps[c].step;
                    v.pcmpos = ch.pcmpos;
                    v.phase = ch.phase;
                    v.loop = (uint8_t)(ch.loop ? 1 : 0);
                    v.end = (uint8_t)(ch.end ? 1 : 0);
                    memcpy(v.pcm, ch.pcm, sizeof(v.pcm));
                }

                me_in_flight = 1;
                __asm__ volatile("" ::: "memory");
                const int me_ok = (!me_hold_requested && psp_me_is_active())
                    ? psp_me_run_audio_job(&me_job, 100u)
                    : 0;
                __asm__ volatile("" ::: "memory");
                me_in_flight = 0;
                if (me_ok < 0)
                {
                    // C9: ME did not confirm stop/ACK within grace window; do not race dst.
                    used_me = true;
                }
                else if (me_ok)
                {
                    bool any_need_io = false;
                    for (int c = 0; c < voice_limit; ++c)
                    {
                        if (me_job.voices[c].run && me_job.voices[c].need_io_fallback)
                        {
                            any_need_io = true;
                            break;
                        }
                    }
                    if (!any_need_io)
                    {
                        used_me = true;
                        audible = me_job.out_audible != 0;
                        if (me_job.out_peak > peak) peak = me_job.out_peak;
                        const uint64_t now_us = platform_time_us();
                        for (int c = 0; c < voice_limit; ++c)
                        {
                            const PspAudioMeVoice& v = me_job.voices[c];
                            if (!v.run) continue;
                            Channel& ch = channels[c];
                            int slot_idx = ch.slot;
                            unsigned gen = ch.gen;
                            if (v.had_error)
                            {
                                if (errors < 8) platform_log("Audio: invalid ADPCM offset=%u frame=%02X/%02X",
                                                             v.first_error_offset, v.first_error_b0, v.first_error_b1);
                                ++errors;
                            }
                            if (ch.first_pending && v.first_decoded)
                            {
                                unsigned delay = (unsigned)(now_us - ch.requested_us);
                                ++first_ready_count; first_ready_total_us += delay;
                                if (delay > first_ready_max_us) first_ready_max_us = delay;
                                ch.first_pending = false;
                            }
                            ch.cursor = v.cursor;
                            ch.loop_cursor = v.loop_cursor;
                            ch.decoder.h1 = v.h1;
                            ch.decoder.h2 = v.h2;
                            ch.loop_decoder.h1 = v.loop_h1;
                            ch.loop_decoder.h2 = v.loop_h2;
                            ch.pcmpos = v.pcmpos;
                            ch.phase = v.phase;
                            ch.loop = v.loop != 0;
                            ch.end = v.end != 0;
                            ch.active = v.active != 0;
                            memcpy(ch.pcm, v.pcm, sizeof(ch.pcm));
                            if (ch.mem_data)
                            {
                                ch.readpos = ch.cursor;
                                ch.buffered = ch.size;
                            }
                            else if (ch.cursor >= v.data_base_cursor)
                            {
                                ch.readpos = ch.cursor - v.data_base_cursor;
                            }
                            else
                            {
                                ch.readpos = 0;
                                ch.buffered = 0;
                            }
                            if (!ch.active)
                            {
                                if (sound_trace && !v.had_error)
                                    platform_log("AudioTrace: end slot=%d gen=%u cursor=%u size=%u", slot_idx, gen, ch.cursor, ch.size);
                                ended[ended_count] = true;
                                ended_slot[ended_count] = slot_idx;
                                ended_gen[ended_count] = gen;
                                ++ended_count;
                                reset_channel(ch);
                            }
                        }
                    }
                }
            }
        }

        if (!used_me)
        {
            memset(mix_buf, 0, sizeof(mix_buf));
            if (!is_suspended)
            {
                for (int c = 0; c < voice_limit; ++c)
                {
                    if (!steps[c].run) continue;
                    Channel& ch = channels[c];
                    int slot_idx = ch.slot;
                    unsigned gen = ch.gen;
                    try_opportunistic_stream_refill(ch);
                    mix_channel(ch, steps[c].left, steps[c].right, steps[c].step);
                    if (!ch.active)
                    {
                        ended[ended_count] = true;
                        ended_slot[ended_count] = slot_idx;
                        ended_gen[ended_count] = gen;
                        ++ended_count;
                        reset_channel(ch);
                    }
                }
            }
        }

        if (ended_count > 0)
        {
            cmd_lock();
            for (int e = 0; e < ended_count; ++e)
            {
                (void)ended[e];
                int s = ended_slot[e];
                if (s >= 0 && s < 64 && slots[s].gen == ended_gen[e])
                {
                    slots[s].active = false;
                    slot_active[s] = false;
                }
            }
            cmd_unlock();
        }
        uint64_t io_delta = total_io_us - io_before;
        uint64_t wall_delta = platform_time_us() - t_mix0;
        if (!used_me && wall_delta > io_delta) total_mix_us += wall_delta - io_delta;
        if (wall_delta > max_block_us) max_block_us = (unsigned)wall_delta;
        if (wall_delta > 40000ULL) ++slow_blocks;
        io_unlock();

        if (!used_me)
        {
            int cur_l = mix_buf[0];
            if (cur_l < -32768) cur_l = -32768;
            else if (cur_l > 32767) cur_l = 32767;
            int cur_r = mix_buf[1];
            if (cur_r < -32768) cur_r = -32768;
            else if (cur_r > 32767) cur_r = 32767;
            short* outp = dst;
            for (int i = 0; i < mix_frames; ++i)
            {
                int next_l = cur_l;
                int next_r = cur_r;
                if (i + 1 < mix_frames)
                {
                    next_l = mix_buf[(i + 1) * 2];
                    if (next_l < -32768) next_l = -32768;
                    else if (next_l > 32767) next_l = 32767;
                    next_r = mix_buf[(i + 1) * 2 + 1];
                    if (next_r < -32768) next_r = -32768;
                    else if (next_r > 32767) next_r = 32767;
                }
                outp[0] = (short)cur_l;
                outp[1] = (short)cur_r;
                outp[2] = (short)((cur_l + next_l) >> 1);
                outp[3] = (short)((cur_r + next_r) >> 1);
                outp += 4;
                int ml = cur_l < 0 ? -cur_l : cur_l;
                int mr = cur_r < 0 ? -cur_r : cur_r;
                if (ml > peak) peak = ml;
                if (mr > peak) peak = mr;
                audible |= (cur_l | cur_r) != 0;
                cur_l = next_l;
                cur_r = next_r;
            }
        }
        ++blocks;
        if (audible) ++nonzero;
        if (capture && capture_bytes < 44100U * 4U * 180U)
        {
            unsigned remaining = 44100U * 4U * 180U - capture_bytes;
            size_t n = fwrite(dst, 1, remaining < sizeof(output[0]) ? remaining : sizeof(output[0]), capture);
            capture_bytes += n;
        }
        output_audio_block(dst);
    }
    return 0;
}

void wave_header(unsigned bytes)
{
    unsigned char h[44] = {'R','I','F','F',0,0,0,0,'W','A','V','E','f','m','t',' ',
        16,0,0,0,1,0,2,0,0x44,0xac,0,0,0x10,0xb1,2,0,4,0,16,0,'d','a','t','a'};
    for (int i = 0; i < 4; ++i) { h[4+i] = (bytes+36) >> (8*i); h[40+i] = bytes >> (8*i); }
    fseek(capture, 0, SEEK_SET);
    fwrite(h, 1, sizeof(h), capture);
}

int find_or_open_archive(const char* absolute, const char* clean)
{
    cmd_lock();
    for (int i = 0; i < archive_limit; ++i)
    {
        if (archives[i].fd >= 0 && strcmp(archives[i].path, absolute) == 0)
        {
            cmd_unlock();
            return i;
        }
    }
    cmd_unlock();

    // Cold path (~5 times per scene): open outside locks so mixer & game threads stay unblocked.
    platform_ms_io_lock();
    int fd = sceIoOpen(absolute, PSP_O_RDONLY, 0);
    platform_ms_io_unlock();
    if (fd < 0)
    {
        if (errors < 8) platform_log("Audio: open failed path=%s fd=%d", clean, fd);
        ++errors;
        return -1;
    }
    ++archive_opens;

    cmd_lock();
    for (int i = 0; i < archive_limit; ++i)
    {
        if (archives[i].fd >= 0 && strcmp(archives[i].path, absolute) == 0)
        {
            cmd_unlock();
            platform_ms_io_lock();
            sceIoClose(fd);
            platform_ms_io_unlock();
            return i;
        }
    }
    for (int i = 0; i < archive_limit; ++i)
    {
        if (archives[i].fd < 0)
        {
            archives[i].fd = fd;
            archives[i].pos = 0;
            snprintf(archives[i].path, sizeof(archives[i].path), "%s", absolute);
            cmd_unlock();
            return i;
        }
    }
    cmd_unlock();

    // Rare eviction when >8 distinct archives are touched without a scene clear.
    io_lock();
    cmd_lock();
    int victim = -1;
    int close_fd = -1;
    for (int i = 0; i < archive_limit; ++i)
    {
        bool in_use = false;
        for (int s = 0; s < 64; ++s)
        {
            if (slots[s].active && slots[s].file_id == i) { in_use = true; break; }
        }
        if (!in_use) { victim = i; break; }
    }
    if (victim >= 0)
    {
        close_fd = archives[victim].fd;
        for (int i = 0; i < sfx_cache_limit; ++i)
        {
            if (sfx_cache[i].used && sfx_cache[i].file_id == victim) sfx_cache[i].used = false;
        }
        archives[victim].fd = fd;
        archives[victim].pos = 0;
        snprintf(archives[victim].path, sizeof(archives[victim].path), "%s", absolute);
    }
    cmd_unlock();
    if (close_fd >= 0)
    {
        platform_ms_io_lock();
        sceIoClose(close_fd);
        platform_ms_io_unlock();
    }
    io_unlock();
    if (victim < 0)
    {
        platform_ms_io_lock();
        sceIoClose(fd);
        platform_ms_io_unlock();
        ++errors;
    }
    return victim;
}
} // namespace

bool psp_audio_init()
{
    if (thread >= 0) return true;
    memset(slots, 0, sizeof(slots));
    memset((void*)slot_active, 0, sizeof(slot_active));
    memset(stream_buf_in_use, 0, sizeof(stream_buf_in_use));
    for (int i = 0; i < archive_limit; ++i) { archives[i].fd = -1; archives[i].pos = 0; archives[i].path[0] = 0; }
    for (int i = 0; i < voice_limit; ++i) { channels[i].stream_buf_idx = -1; reset_channel(channels[i]); }
    if (!sfx_slab_raw)
    {
        sfx_slab_raw = (unsigned char*)malloc(sfx_cache_slab_bytes + 63U);
        sfx_slab = sfx_slab_raw ? (unsigned char*)(((uintptr_t)sfx_slab_raw + 63U) & ~(uintptr_t)63U) : NULL;
    }
    if (!stream_bufs_raw)
    {
        stream_bufs_raw = (unsigned char*)malloc((size_t)stream_buf_limit * stream_buf_bytes + 63U);
        stream_bufs = stream_bufs_raw ? (unsigned char*)(((uintptr_t)stream_bufs_raw + 63U) & ~(uintptr_t)63U) : NULL;
    }
    reset_sfx_cache();
    if (!getcwd(cached_cwd, sizeof(cached_cwd))) cached_cwd[0] = 0;
    played = rejected = stolen = errors = blocks = nonzero = capture_bytes = 0;
    peak_voices = 0;
    archive_opens = io_reads = cache_hits = 0;
    cache_misses = cache_fallback = sfx_slab_peak = 0;
    first_ready_count = first_ready_max_us = 0; first_ready_total_us = 0;
    total_mix_us = total_io_us = 0;
    max_block_us = slow_blocks = ms_busy_defers = 0;
    peak = 0;
    suspended = false;
    resume_seen = platform_resume_generation();
    output_recoveries = resume_recoveries = 0;

    cmd_sema = sceKernelCreateSema("bfbb_audio_cmd", 0, 1, 1, NULL);
    io_sema = sceKernelCreateSema("bfbb_audio_io", 0, 1, 1, NULL);
    audio_channel = sceAudioChReserve(PSP_AUDIO_NEXT_CHANNEL, output_frames, PSP_AUDIO_FORMAT_STEREO);
    if (cmd_sema < 0 || io_sema < 0 || audio_channel < 0) { psp_audio_exit(); return false; }

    FILE* marker = fopen("audiocapture.txt", "rb");
    if (marker) { fclose(marker); capture = fopen("audio-capture.wav", "wb"); if (capture) wave_header(0); }
    marker = fopen("soundtrace.txt", "rb");
    sound_trace = marker != NULL;
    if (marker) fclose(marker);
    me_job_seq = 0;
    psp_me_init();
    PspMeStats me_st;
    psp_me_get_stats(&me_st);
    platform_log("MediaEngine: enabled=%u selftest=%u model=%u table=%u reason=%s",
                 me_st.enabled, me_st.selftest_ok, me_st.model, me_st.table_id,
                 me_st.reason ? me_st.reason : "?");

    running = true;
    thread = sceKernelCreateThread("bfbb_audio", mixer, 0x18, 16384, PSP_THREAD_ATTR_USER, NULL);
    if (thread < 0 || sceKernelStartThread(thread, 0, NULL) < 0)
    {
        running = false;
        if (thread >= 0) sceKernelDeleteThread(thread);
        thread = -1;
        psp_audio_exit();
        return false;
    }
    platform_log("Audio: %uHz->%uHz stereo, %d voices, %d-frame blocks, %uKiB SFX cache (max %uKiB) + %dx%uKiB stream bufs, buffers=%uKiB",
                 mix_rate, output_rate, voice_limit, output_frames,
                 (unsigned)(sfx_slab ? (sfx_cache_slab_bytes / 1024U) : 0U),
                 (unsigned)(sfx_cache_max_item / 1024U),
                 stream_bufs ? stream_buf_limit : 0,
                 (unsigned)(stream_buf_bytes / 1024U),
                 (unsigned)((sizeof(channels) + (sfx_slab ? sfx_cache_slab_bytes : 0U) +
                             (stream_bufs ? (stream_buf_limit * stream_buf_bytes) : 0U)) / 1024U));
    return true;
}

void psp_audio_exit()
{
    running = false;
    bool forced_kill = false;
    if (thread >= 0)
    {
        SceUInt timeout = 1000000U;
        int rc = sceKernelWaitThreadEnd(thread, &timeout);
        if (rc < 0)
        {
            forced_kill = true;
            platform_log("Audio: mixer wait timeout/error rc=0x%08X; terminating thread", (unsigned)rc);
            sceKernelTerminateDeleteThread(thread);
        }
        else
        {
            sceKernelDeleteThread(thread);
        }
        thread = -1;
    }
    if (!forced_kill && io_sema >= 0 && cmd_sema >= 0) psp_audio_clear();
    else
    {
        for (int i = 0; i < archive_limit; ++i)
        {
            if (archives[i].fd >= 0) { sceIoClose(archives[i].fd); archives[i].fd = -1; }
        }
    }
    if (sfx_slab_raw) { free(sfx_slab_raw); sfx_slab_raw = NULL; sfx_slab = NULL; }
    if (stream_bufs_raw) { free(stream_bufs_raw); stream_bufs_raw = NULL; stream_bufs = NULL; }
    memset(stream_buf_in_use, 0, sizeof(stream_buf_in_use));
    if (audio_channel >= 0) { sceAudioChRelease(audio_channel); audio_channel = -1; }
    if (cmd_sema >= 0) { sceKernelDeleteSema(cmd_sema); cmd_sema = -1; }
    if (io_sema >= 0) { sceKernelDeleteSema(io_sema); io_sema = -1; }
    if (capture) { wave_header(capture_bytes); fclose(capture); capture = NULL; }
    PspMeStats me_st;
    psp_me_get_stats(&me_st);
    psp_me_shutdown();
    platform_log("MediaEngine: exit enabled=%u jobs_ok=%u fallback=%u timeouts=%u reinit=%u/%u wait_ms=%u reason=%s",
                 me_st.enabled, me_st.jobs_ok, me_st.jobs_fallback, me_st.timeouts,
                 me_st.reinit_ok, me_st.reinit_fail, (unsigned)(me_st.me_wait_us / 1000ULL),
                 me_st.reason ? me_st.reason : "?");
    platform_log("Audio: exit played=%u rejected=%u errors=%u blocks=%u nonzero=%u peak=%d capture_bytes=%u opens=%u reads=%u cache_hits=%u mix_ms=%u io_ms=%u stolen=%u output_recoveries=%u resumes=%u",
                 played, rejected, errors, blocks, nonzero, peak, capture_bytes,
                 archive_opens, io_reads, cache_hits,
                 (unsigned)(total_mix_us / 1000ULL), (unsigned)(total_io_us / 1000ULL), stolen,
                 output_recoveries, resume_recoveries);
    platform_log("AudioFirstReady: count=%u mean_us=%u max_us=%u (request to first decoded ADPCM frame; not audible output latency)",
        first_ready_count, first_ready_count ? (unsigned)(first_ready_total_us / first_ready_count) : 0, first_ready_max_us);
    platform_log("AudioCache: capacity=%u peak=%u hit=%u miss=%u fallback=%u",
        sfx_cache_slab_bytes, sfx_slab_peak, cache_hits, cache_misses, cache_fallback);
    platform_log("AudioTiming: max_block_us=%u slow_blocks=%u ms_busy_defers=%u",
        max_block_us, slow_blocks, ms_busy_defers);
    platform_log("AudioVoices: capacity=%d peak=%u", voice_limit, peak_voices);
}

// Called with cmd_sema held. Music/dialogue/cutscenes are never SFX victims;
// otherwise prefer the lowest engine priority, then the oldest equal-priority SFX.
static bool choose_voice_victim(int slot, unsigned priority, int& victim)
{
    int count = 0;
    int muted_victim = -1;
    victim = -1;
    for (int i = 0; i < 64; ++i)
    {
        if (i == slot || !slots[i].active) continue;
        ++count;
        if (slots[i].protected_voice) continue;
        if (!slots[i].paused && slots[i].left == 0 && slots[i].right == 0)
        {
            if (muted_victim < 0 || slots[i].priority < slots[muted_victim].priority ||
                (slots[i].priority == slots[muted_victim].priority && slots[i].started < slots[muted_victim].started))
                muted_victim = i;
            continue;
        }
        if (slots[i].priority > priority) continue;
        if (victim < 0 || slots[i].priority < slots[victim].priority ||
            (slots[i].priority == slots[victim].priority && slots[i].started < slots[victim].started))
            victim = i;
    }
    if (count < voice_limit) { victim = -1; return true; }
    if (muted_victim >= 0 && (priority > 0 || slots[muted_victim].priority <= priority))
    {
        victim = muted_victim;
        return true;
    }
    return victim >= 0;
}

bool psp_audio_play(int slot, const char* path, unsigned offset, unsigned size, unsigned rate, bool loop, bool paused,
                    unsigned priority, bool protected_voice)
{
    const uint64_t requested_us = platform_time_us();
    if (thread < 0 || slot < 0 || slot >= 64 || !path || size < 16 || (size & 15) || rate < 4000 || rate > 48000)
        return false;

    // Check admission before filesystem I/O, but only evict after a successful open.
    cmd_lock();
    int victim = -1;
    if (!choose_voice_victim(slot, priority, victim))
    {
        slots[slot].active = false;
        slot_active[slot] = false;
        ++slots[slot].gen;
        ++rejected;
        cmd_unlock();
        return false;
    }
    cmd_unlock();

    char clean[256];
    unsigned pi = 0;
    for (; path[pi] && pi + 1 < sizeof(clean); ++pi) clean[pi] = path[pi] == '\\' ? '/' : path[pi];
    clean[pi] = 0;
    char absolute[512];
    if (!strchr(clean, ':')) snprintf(absolute, sizeof(absolute), "%s/%s", cached_cwd, clean);
    else snprintf(absolute, sizeof(absolute), "%s", clean);

    int file_id = find_or_open_archive(absolute, clean);
    if (file_id < 0)
    {
        cmd_lock();
        slots[slot].active = false;
        slot_active[slot] = false;
        ++slots[slot].gen;
        cmd_unlock();
        return false;
    }

    cmd_lock();
    if (!choose_voice_victim(slot, priority, victim))
    {
        slots[slot].active = false;
        slot_active[slot] = false;
        ++slots[slot].gen;
        ++rejected;
        cmd_unlock();
        return false;
    }
    if (victim >= 0)
    {
        if (sound_trace) platform_log("AudioTrace: steal slot=%d priority=%u left=%d right=%d by=%d priority=%u", victim, slots[victim].priority, slots[victim].left, slots[victim].right, slot, priority);
        slots[victim].active = false;
        slot_active[victim] = false;
        ++slots[victim].gen;
        ++stolen;
    }
    SlotCmd& sc = slots[slot];
    sc.active = true;
    sc.paused = paused;
    sc.loop = loop;
    sc.priority = priority;
    sc.protected_voice = protected_voice;
    sc.started = played;
    sc.requested_us = requested_us;
    sc.file_id = file_id;
    sc.start = offset;
    sc.size = size;
    sc.left = sc.right = 16384;
    sc.step = (rate == mix_rate) ? 65536U : (rate == mix_rate * 2U) ? 131072U : (unsigned)((double)rate / mix_rate * 65536.0);
    ++sc.gen;
    slot_active[slot] = true;
    ++played;
    unsigned active_count = 0;
    for (int i = 0; i < 64; ++i) if (slots[i].active) ++active_count;
    if (active_count > peak_voices) peak_voices = active_count;
    if (played <= 8) platform_log("Audio: play voice=%d path=%s offset=%u size=%u rate=%u loop=%d", slot, clean, offset, size, rate, loop);
    cmd_unlock();
    return true;
}

void psp_audio_stop(int slot)
{
    if (thread < 0 || slot < 0 || slot >= 64) return;
    cmd_lock();
    slots[slot].active = false;
    slot_active[slot] = false;
    ++slots[slot].gen;
    cmd_unlock();
}

void psp_audio_pause(int slot, bool pause)
{
    if (thread < 0 || slot < 0 || slot >= 64) return;
    cmd_lock();
    slots[slot].paused = pause;
    cmd_unlock();
}

bool psp_audio_active(int slot)
{
    if (thread < 0 || slot < 0 || slot >= 64) return false;
    return slot_active[slot];
}

void psp_audio_params(int slot, float left, float right, float ratio)
{
    if (thread < 0 || slot < 0 || slot >= 64) return;
    if (!isfinite(left) || !isfinite(right) || !isfinite(ratio)) return;
    if (left < -1.0f) left = -1.0f; if (left > 1.0f) left = 1.0f;
    if (right < -1.0f) right = -1.0f; if (right > 1.0f) right = 1.0f;
    if (ratio < 0.05f) ratio = 0.05f; if (ratio > 4.0f) ratio = 4.0f;
    int il = (int)(left * 16384.0f);
    int ir = (int)(right * 16384.0f);
    unsigned st = (unsigned)(ratio * (65536.0f * (float)(output_rate / mix_rate)) + 0.5f);
    if (st >= 65534U && st <= 65538U) st = 65536U;
    else if (st >= 131070U && st <= 131074U) st = 131072U;
    cmd_lock();
    slots[slot].left = il;
    slots[slot].right = ir;
    slots[slot].step = st;
    cmd_unlock();
}

void psp_audio_suspend(bool pause)
{
    if (thread < 0) return;
    cmd_lock();
    suspended = pause;
    cmd_unlock();
}

void psp_audio_me_hold(bool hold)
{
    if (hold)
    {
        me_hold_requested = 1;
        __asm__ volatile("" ::: "memory");
        for (int i = 0; i < 1000 && (me_in_flight || me_resuming); ++i)
        {
            sceKernelDelayThread(1000);
        }
        if (!me_in_flight && !me_resuming)
        {
            psp_me_shutdown();
        }
    }
    else
    {
        if (!platform_power_suspended())
        {
            psp_me_on_resume();
        }
        __asm__ volatile("" ::: "memory");
        me_hold_requested = 0;
    }
}

void psp_audio_clear()
{
    if (io_sema < 0 || cmd_sema < 0) return;
    int close_fds[archive_limit];
    int close_count = 0;
    io_lock();
    cmd_lock();
    for (int i = 0; i < 64; ++i)
    {
        slots[i].active = false;
        slot_active[i] = false;
        ++slots[i].gen;
    }
    for (int c = 0; c < voice_limit; ++c) reset_channel(channels[c]);
    reset_sfx_cache();
    for (int i = 0; i < archive_limit; ++i)
    {
        if (archives[i].fd >= 0) { close_fds[close_count++] = archives[i].fd; archives[i].fd = -1; }
        archives[i].pos = 0;
        archives[i].path[0] = 0;
    }
    cmd_unlock();
    for (int i = 0; i < close_count; ++i)
    {
        platform_ms_io_lock();
        sceIoClose(close_fds[i]);
        platform_ms_io_unlock();
    }
    io_unlock();
}
