#include "iSnd.h"
#include "xSnd.h"
#include "xJaw.h"
#include "xpkrsvc.h"
#include "xstransvc.h"
#include "psp_audio.h"
extern "C" {
#include "platform.h"
}
#include <string.h>
#include <math.h>
#include <stdio.h>
// ============================================================================
// iSnd: bounded software ADPCM mixer; stripped archives retain dialogue timing.
// ============================================================================
// xSnd.cpp (non-PS2 build) casts iSndLookup()'s return pointer to a GC iSndLookupInfo
// struct with sample_rate at +0x08 and ID at +0x64 (larger than iSndFileInfo!).
// Back s_dummy_snd_info with a 128-byte union so BOTH iSndFileInfo and GC iSndLookupInfo
// offsets read valid values instead of out-of-bounds .bss garbage.
union PspSndLookupBuf
{
    iSndFileInfo ps2;
    struct
    {
        U32 num_samples; // 0x00
        U32 num_nibbles; // 0x04
        U32 sample_rate; // 0x08
        U8  pad0C[0x58]; // 0x0C
        S32 ID;          // 0x64
    } gc;
    U8 raw[128];
};
static PspSndLookupBuf s_dummy_snd_buf;
static uint64_t s_voice_expire_us[64];
static uint64_t s_voice_pause_us[64];
static bool s_real_voice[64];
static bool s_params_valid[64];
static bool s_pause_valid[64], s_last_pause[64];
static float s_last_left[64];
static float s_last_right[64];
static float s_last_ratio[64];
static float s_last_pitch[64];
static float s_last_pitch_scale[64];
static bool s_cd_suspended;
static bool s_sound_trace;
extern S32 pkr_sector_size;
extern "C" void psp_cutscene_clock_reset(void);

static bool voice_paused(U32 i)
{
    // xCutscene uses this sentinel both while priming a stream and on a bad-read
    // pause. A zero resampling ratio is clamped by the mixer, so pause the slot
    // instead of letting the decoder creep forward at its minimum rate.
    return s_voice_pause_us[i] != 0 || gSnd.voice[i].pitch <= -99999.0f ||
           (s_cd_suspended && (gSnd.voice[i].flags & 4U));
}

static void apply_voice_pause(U32 i)
{
    const bool paused = voice_paused(i);
    if (!s_pause_valid[i] || paused != s_last_pause[i])
    {
        psp_audio_pause(i, paused);
        s_last_pause[i] = paused;
        s_pause_valid[i] = true;
    }
}

struct SoundMeta { U32 size, rate, interleave, channels; };
static bool sound_meta(U32 id, SoundMeta& meta)
{
    for (int bank = 0; ; ++bank)
    {
        U32 size = 0;
        U32* table = (U32*)xSTFindAssetByType('SNDI', bank, &size);
        if (!table) return false;
        if (size < 8) continue;
        U32 count = table[0] + table[1];
        if (count < table[0] || count > (size - 8) / 48) continue;
        for (U32 i = 0; i < count; ++i)
        {
            U32* header = table + 2 + i * 12;
            if (header[0] == 0x70474156U && header[2] == id)
            {
                meta.size = header[3]; meta.rate = header[4];
                meta.interleave = header[5]; meta.channels = header[6];
                return meta.rate >= 4000 && meta.rate <= 48000;
            }
        }
    }
}
static void sound_params(U32 i)
{
    xSndVoiceInfo& v = gSnd.voice[i];
    apply_voice_pause(i);
    float left = v.vol, right = v.vol;
    if (v.flags & 8U)
    {
        xSndInternalUpdateVoicePos(&v);
        float x = v.playPos.x - gSnd.pos.x, y = v.playPos.y - gSnd.pos.y, z = v.playPos.z - gSnd.pos.z;
        float distance = x*x + y*y + z*z;
        if (distance >= v.outerRadius2)
        {
            left = 0.0f;
            right = 0.0f;
        }
        else
        {
            float attenuation = 1.0f;
            if (distance > v.innerRadius2 && v.outerRadius2 > v.innerRadius2)
                attenuation = (v.outerRadius2 - distance) / (v.outerRadius2 - v.innerRadius2);
            // sceGumLookAt uses screen-right = camera.at x camera.up, which is
            // opposite to RW camera.right used by xSnd's listener orientation.
            float pan = distance > 0.0001f ? -(x*gSnd.right.x + y*gSnd.right.y + z*gSnd.right.z) / sqrtf(distance) : 0.0f;
            if (pan < -1.0f) pan = -1.0f;
            if (pan > 1.0f) pan = 1.0f;
            left *= attenuation * (pan > 0.0f ? 1.0f - pan : 1.0f);
            right *= attenuation * (pan < 0.0f ? 1.0f + pan : 1.0f);
        }
    }
    float category = v.category >= 0 && v.category < SND_CAT_NUM_CATEGORIES ? gSnd.categoryVolFader[v.category] : 1.0f;
    left *= category; right *= category;
    if (!gSnd.stereo) left = right = left > right ? left : right;
    float pitch_scale = 1.0f;
    if (v.pitch != 0.0f && v.pitch > -99999.0f)
    {
        if (s_params_valid[i] && v.pitch == s_last_pitch[i]) pitch_scale = s_last_pitch_scale[i];
        else
        {
            pitch_scale = powf(2.0f, v.pitch / 12.0f);
            s_last_pitch[i] = v.pitch;
            s_last_pitch_scale[i] = pitch_scale;
        }
    }
    else
    {
        s_last_pitch[i] = 0.0f;
        s_last_pitch_scale[i] = 1.0f;
    }
    float ratio = (float)v.sample_rate * (1.0f / 44100.0f) * pitch_scale;
    if (s_params_valid[i] &&
        fabsf(left - s_last_left[i]) < 0.0005f &&
        fabsf(right - s_last_right[i]) < 0.0005f &&
        fabsf(ratio - s_last_ratio[i]) < 0.0001f)
    {
        return;
    }
    s_params_valid[i] = true;
    s_last_left[i] = left;
    s_last_right[i] = right;
    s_last_ratio[i] = ratio;
    psp_audio_params(i, left, right, ratio);
}

static void isnd_clear_all_voices()
{
    psp_audio_clear();
    for (U32 i = 0; i < XSND_VOICE_COUNT && i < 64; ++i)
    {
        gSnd.voice[i].sndID = 0;
        gSnd.voice[i].flags = 0;
        gSnd.voice[i].lock_owner = 0;
        s_voice_expire_us[i] = 0;
        s_voice_pause_us[i] = 0;
        s_real_voice[i] = false;
        s_params_valid[i] = false;
        s_pause_valid[i] = false;
    }
}

void iSndInit()
{
    FILE* marker = fopen("soundtrace.txt", "rb");
    s_sound_trace = marker != NULL;
    if (marker) fclose(marker);
    memset(&s_dummy_snd_buf, 0, sizeof(s_dummy_snd_buf));
    s_dummy_snd_buf.ps2.ID = 0x1000;
    s_dummy_snd_buf.ps2.sample_rate = 22050;
    s_dummy_snd_buf.gc.sample_rate = 22050;
    s_dummy_snd_buf.gc.ID = 0x1000;
    isnd_clear_all_voices();
    s_cd_suspended = false;
    psp_audio_init();
}

void iSndExit()
{
    isnd_clear_all_voices();
    psp_audio_exit();
}

void iSndSetEnvironmentalEffect(isound_effect) {}
void iSndInitSceneLoaded() {}

bool iSndIsPlaying(U32 assetID)
{
    if (assetID == 0) return false;
    for (U32 i = 0; i < XSND_VOICE_COUNT; ++i)
    {
        if ((gSnd.voice[i].flags & 1U) && gSnd.voice[i].assetID == assetID) return true;
    }
    return false;
}

bool iSndIsPlaying(U32 assetID, U32 parid)
{
    for (U32 i = 0; i < XSND_VOICE_COUNT; ++i)
    {
        if ((gSnd.voice[i].flags & 1U) && (!assetID || gSnd.voice[i].assetID == assetID) && gSnd.voice[i].parentID == parid)
        {
            return true;
        }
    }
    return false;
}

bool iSndIsPlayingByHandle(U32 handle)
{
    if (handle == 0) return false;
    for (U32 i = 0; i < XSND_VOICE_COUNT; ++i)
    {
        if ((gSnd.voice[i].flags & 1U) && gSnd.voice[i].sndID == handle) return true;
    }
    return false;
}

iSndFileInfo* iSndLookup(U32 id)
{
    if (id == 0) return NULL;
    st_PKR_ASSET_TOCINFO ainfo;
    bool is_stream = (xSTGetAssetInfo(id, &ainfo) && ainfo.typeref && ainfo.typeref->typetag == 0x534E4453U);
    S32 internal_id = is_stream ? 1 : 0x1000;
    memset(&s_dummy_snd_buf, 0, sizeof(s_dummy_snd_buf));
    // Populate GC iSndLookupInfo layout (+0x08 sample_rate, +0x64 ID) used by xSnd.cpp
    s_dummy_snd_buf.gc.num_samples = 22050;
    s_dummy_snd_buf.gc.num_nibbles = 22050;
    SoundMeta meta;
    s_dummy_snd_buf.gc.sample_rate = sound_meta(id, meta) ? meta.rate : 22050;
    s_dummy_snd_buf.gc.ID = internal_id;
    return &s_dummy_snd_buf.ps2;
}

void iSndPause(U32 snd, U32 pause)
{
    for (U32 i = 0; i < XSND_VOICE_COUNT; ++i) if (gSnd.voice[i].sndID == snd && (gSnd.voice[i].flags & 1U))
    {
        if (gSnd.voice[i].category == SND_CAT_CUTSCENE &&
            (!!pause != (s_voice_pause_us[i] != 0))) psp_cutscene_clock_reset();
        if (pause && !s_voice_pause_us[i]) s_voice_pause_us[i] = platform_time_us();
        if (!pause && s_voice_pause_us[i])
        {
            if (s_voice_expire_us[i]) s_voice_expire_us[i] += platform_time_us() - s_voice_pause_us[i];
            s_voice_pause_us[i] = 0;
        }
        apply_voice_pause(i);
    }
}

void iSndStop(U32 snd)
{
    if (snd == 0) return;
    for (U32 i = 0; i < XSND_VOICE_COUNT && i < 64; ++i)
    {
        if (gSnd.voice[i].sndID == snd)
        {
            if (s_sound_trace && (gSnd.voice[i].flags & 1U))
                platform_log("SoundTrace: stop slot=%u id=%08X handle=%u", i, gSnd.voice[i].assetID, snd);
            gSnd.voice[i].sndID = 0;
            gSnd.voice[i].flags = 0;
            s_voice_expire_us[i] = 0;
            s_voice_pause_us[i] = 0;
            s_real_voice[i] = false;
            s_params_valid[i] = false;
            s_pause_valid[i] = false;
            psp_audio_stop(i);
        }
    }
}

void iSndUpdate()
{
    uint64_t now = platform_time_us();
    for (U32 i = 0; i < XSND_VOICE_COUNT && i < 64; ++i)
    {
        if (s_real_voice[i])
        {
            if (!(gSnd.voice[i].flags & 1U)) { psp_audio_stop(i); s_real_voice[i] = false; }
            else if (!psp_audio_active(i)) { gSnd.voice[i].flags &= ~1U; s_real_voice[i] = false; }
            else sound_params(i);
        }
        if ((gSnd.voice[i].flags & 1U) && !s_voice_pause_us[i] && s_voice_expire_us[i] > 0 && now >= s_voice_expire_us[i])
        {
            gSnd.voice[i].flags &= ~1U;
            s_voice_expire_us[i] = 0;
        }
    }
}

static bool is_narration_voice(const xSndVoiceInfo& v)
{
    return v.category == SND_CAT_GAME &&
           (v.flags & 4U) && !(v.flags & (8U | 0x8000U));
}

static bool is_voice_out_of_range(const xSndVoiceInfo& v)
{
    if (!(v.flags & 8U)) return false;
    float dx = v.playPos.x - gSnd.pos.x;
    float dy = v.playPos.y - gSnd.pos.y;
    float dz = v.playPos.z - gSnd.pos.z;
    return dx * dx + dy * dy + dz * dz >= v.outerRadius2;
}

static bool is_voice_muted(U32 i)
{
    const xSndVoiceInfo& v = gSnd.voice[i];
    if (s_voice_pause_us[i] != 0) return false;
    if (s_params_valid[i])
        return s_last_left[i] == 0.0f && s_last_right[i] == 0.0f;
    return is_voice_out_of_range(v) || v.vol <= 0.0f;
}

static float voice_audible_level(U32 i)
{
    if (s_params_valid[i])
    {
        float l = fabsf(s_last_left[i]);
        float r = fabsf(s_last_right[i]);
        return l > r ? l : r;
    }
    if (is_voice_out_of_range(gSnd.voice[i])) return 0.0f;
    return gSnd.voice[i].vol;
}

static void release_voice_slot(U32 i)
{
    if (gSnd.voice[i].sndID != 0 && (gSnd.voice[i].flags & 1U))
    {
        iSndStop(gSnd.voice[i].sndID);
    }
    gSnd.voice[i].flags &= ~1U;
    s_voice_expire_us[i] = 0;
    s_voice_pause_us[i] = 0;
    s_real_voice[i] = false;
    s_params_valid[i] = false;
    s_pause_valid[i] = false;
    psp_audio_stop(i);
}

S32 iSndFindFreeVoice(U32 priority, U32 flags, U32 owner)
{
    const U32 kStreamVoiceCount = 6U;
    U32 start = (flags & 4U) ? 0U : kStreamVoiceCount;
    U32 end = (flags & 4U) ? kStreamVoiceCount : (U32)XSND_VOICE_COUNT;
    if (end > 64U) end = 64U;

    // Locked stream owners (e.g. zTalkBox double-buffered dialog) always reuse
    // their owned slot first, matching retail GC/PS2 behavior.
    if ((flags & 4U) && owner != 0)
    {
        for (U32 i = start; i < end; ++i)
        {
            if (gSnd.voice[i].lock_owner == owner)
            {
                if (gSnd.voice[i].flags & 1U) release_voice_slot(i);
                return (S32)i;
            }
        }
    }

    for (U32 i = start; i < end; ++i)
    {
        if (!(gSnd.voice[i].flags & 1U) && gSnd.voice[i].lock_owner == 0)
        {
            return (S32)i;
        }
    }

    // Pool is full (e.g. 6 stream slots occupied by looping background SNDS in JF01/JF03).
    // Evict an unlocked muted or lower-priority voice instead of silently dropping
    // player voice lines/narration/music. Protected categories are never evicted.
    U32 req_prio = priority > 255U ? 255U : priority;
    if ((flags & 4U) && !(flags & 0x8000U) && req_prio < 220U)
    {
        req_prio = 220U;
    }

    S32 victim = -1;
    bool victim_muted = false;
    U32 victim_prio = 0;
    float victim_vol = 0.0f;
    U32 victim_snd_id = 0;

    for (U32 i = start; i < end; ++i)
    {
        const xSndVoiceInfo& v = gSnd.voice[i];
        if (v.lock_owner != 0 || (v.flags & 0xC0U)) continue;
        if (v.category == SND_CAT_MUSIC || v.category == SND_CAT_DIALOG ||
            v.category == SND_CAT_CUTSCENE) continue;

        const bool cand_narration = is_narration_voice(v);
        const bool cand_muted = !cand_narration && is_voice_muted(i);
        U32 cand_prio = v.priority > 255U ? 255U : v.priority;
        if (cand_narration)
        {
            if (cand_prio < 220U) cand_prio = 220U;
        }
        else if (cand_muted)
        {
            cand_prio = 0U;
        }

        if (cand_muted)
        {
            if (req_prio == 0U && cand_prio > req_prio) continue;
        }
        else if (cand_prio >= req_prio)
        {
            continue;
        }

        float cand_vol = cand_muted ? 0.0f : voice_audible_level(i);
        bool better = false;
        if (victim < 0)
        {
            better = true;
        }
        else if (cand_muted != victim_muted)
        {
            better = cand_muted;
        }
        else if (cand_prio != victim_prio)
        {
            better = cand_prio < victim_prio;
        }
        else if (cand_vol != victim_vol)
        {
            better = cand_vol < victim_vol;
        }
        else
        {
            better = (S32)(v.sndID - victim_snd_id) < 0;
        }

        if (better)
        {
            victim = (S32)i;
            victim_muted = cand_muted;
            victim_prio = cand_prio;
            victim_vol = cand_vol;
            victim_snd_id = v.sndID;
        }
    }

    if (victim >= 0)
    {
        if (s_sound_trace)
            platform_log("SoundTrace: evict slot=%d id=%08X prio=%u muted=%u by_prio=%u flags=%X",
                         victim, gSnd.voice[victim].assetID, victim_prio, (U32)victim_muted, req_prio, flags);
        release_voice_slot((U32)victim);
        return victim;
    }

    if (s_sound_trace)
        platform_log("SoundTrace: no_free_voice prio=%u flags=%X owner=%08X", req_prio, flags, owner);
    return -1;
}

S32 iSndPlay(xSndVoiceInfo* vp)
{
    if (!vp) return 0;
    ptrdiff_t idx = vp - gSnd.voice;
    if (idx < 0 || idx >= 64) return 0;
    psp_audio_stop(idx); s_real_voice[idx] = false; s_params_valid[idx] = false; s_voice_pause_us[idx] = 0;
    s_pause_valid[idx] = false;
    SoundMeta meta; st_PKR_ASSET_TOCINFO info;
    if (!(vp->flags & 0x400U) && sound_meta(vp->assetID, meta) &&
        xSTGetAssetInfo(vp->assetID, &info) && info.size > 0)
    {
        const char* path = xST_xAssetID_HIPFullPath(vp->assetID);
        // Interleaved multichannel music needs a separate streaming path.
        if (meta.channels > 1 || meta.size > info.size) return 0;
        U32 play_priority = vp->priority;
        const bool narration = is_narration_voice(*vp);
        if (vp->category == SND_CAT_GAME)
        {
            if (narration)
            {
                // 2D non-looping SNDS streams (level flythrough narrators, spoken xSFX)
                // must not be evicted by ambient/3D game SFX under the mixer cap.
                if (play_priority < 220U) play_priority = 220U;
            }
            else if (is_voice_out_of_range(*vp))
            {
                play_priority = 0U;
            }
        }
        bool good = psp_audio_play(idx, path, info.sector * (U32)pkr_sector_size + info.plus_offset,
                                  meta.size, meta.rate, (vp->flags & 0x8000U) != 0,
                                  voice_paused((U32)idx), play_priority,
                                  vp->category == SND_CAT_MUSIC || vp->category == SND_CAT_DIALOG ||
                                  vp->category == SND_CAT_CUTSCENE || narration);
        if (s_sound_trace)
            platform_log("SoundTrace: play slot=%u id=%08X handle=%u flags=%X cat=%u priority=%u ok=%u size=%u rate=%u pos=%.2f,%.2f,%.2f listener=%.2f,%.2f,%.2f radius=%.2f",
                (U32)idx, vp->assetID, vp->sndID, vp->flags, (U32)vp->category, play_priority, good,
                meta.size, meta.rate, vp->playPos.x, vp->playPos.y, vp->playPos.z,
                gSnd.pos.x, gSnd.pos.y, gSnd.pos.z, vp->outerRadius2);
        if (good) {
            s_last_pause[idx] = voice_paused((U32)idx); s_pause_valid[idx] = true;
            s_real_voice[idx] = true; s_voice_expire_us[idx] = 0; sound_params(idx);
            return vp->sndID ? (S32)vp->sndID : 1;
        }
        return 0;
    }
    // Give dialog/stream lines their real jaw-synced duration (when JAW data exists) so
    // zTalkBox and zEntPlayerSpeakStart stay synchronized with lip animation; pressing X
    // calls iSndStop() to advance immediately.
    uint64_t dur_us = 150000ULL;
    if (s_sound_trace) platform_log("SoundTrace: virtual slot=%u id=%08X flags=%X cat=%u", (U32)idx, vp->assetID, vp->flags, (U32)vp->category);
    if (vp->category == SND_CAT_DIALOG || (vp->flags & 4U))
    {
        dur_us = 3500000ULL;
        void* jaw = xJaw_FindData(vp->assetID);
        if (jaw)
        {
            S32 frames = *(S32*)jaw;
            if (frames > 0 && frames < 36000)
            {
                uint64_t jaw_us = (uint64_t)((double)frames * (1000000.0 / 60.0)) + 200000ULL;
                if (jaw_us < 600000ULL) jaw_us = 600000ULL;
                dur_us = jaw_us;
            }
        }
    }
    s_voice_expire_us[idx] = platform_time_us() + dur_us;
    return vp->sndID ? (S32)vp->sndID : 1;
}

S32 iSndPrepStream(xSndVoiceInfo*) { return 1; }
S32 iSndPlayStream(xSndVoiceInfo* vp) { return iSndPlay(vp); }
S32 iSndPlayMemStream(xSndVoiceInfo* vp) { return iSndPlay(vp); }
S32 iSndPlaySound(xSndVoiceInfo* vp) { return iSndPlay(vp); }
void iSndSetVol(U32 snd, F32 vol)
{ for (U32 i = 0; i < XSND_VOICE_COUNT; ++i) if (gSnd.voice[i].sndID == snd) { gSnd.voice[i].vol = vol; if (s_real_voice[i]) sound_params(i); } }
void iSndSetPitch(U32 snd, F32 pitch)
{ for (U32 i = 0; i < XSND_VOICE_COUNT; ++i) if (gSnd.voice[i].sndID == snd) { gSnd.voice[i].pitch = pitch; if (s_real_voice[i]) sound_params(i); } }
void iSndStartStereo(U32 left, U32 right, F32 pitch)
{
    iSndSetPitch(left, pitch);
    iSndSetPitch(right, pitch);
}
void iSndStereo(U32 stereo) { gSnd.stereo = stereo; }
void iSndWaitForDeadSounds() {}
void iSndSuspendCD(U32 suspend)
{
    s_cd_suspended = suspend != 0;
    for (U32 i = 0; i < XSND_VOICE_COUNT; ++i) if (gSnd.voice[i].flags & 4U)
        apply_voice_pause(i);
}
void iSndSceneExit() { isnd_clear_all_voices(); }
S32 iSndLoadSounds(void*) { return 1; }
void iSndDIEDIEDIE() { isnd_clear_all_voices(); }
void iSndSetExternalCallback(iSndExternalCallback) {}
void iSndSuspend() { psp_cutscene_clock_reset(); psp_audio_suspend(true); }
void iSndResume() { psp_cutscene_clock_reset(); psp_audio_suspend(false); }
F32 iSndGetVol(U32 snd)
{
    if (snd == 0) return 0.0f;
    for (U32 i = 0; i < XSND_VOICE_COUNT; ++i)
        if ((gSnd.voice[i].flags & 1U) && gSnd.voice[i].sndID == snd) return gSnd.voice[i].vol;
    return 0.0f;
}

