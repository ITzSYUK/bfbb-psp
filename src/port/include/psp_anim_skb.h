#pragma once

#include <math.h>
#include <stdint.h>

// Portable, FPU-safe implementation of iAnimSKB translation extraction and adjustment.
// Matches original BFBB GC/PS2 behavior (used by PlayerLedgeInit for LedgeGrab01 across
// SpongeBob, Patrick, and Sandy, and PlayerHackFixBbashMiss for Bubble Bash) while guarding
// against divide-by-zero when all prior keys on an axis are zero or duration is degenerate.

template <typename HeaderT, typename KeyT, typename Vec3T>
static inline int32_t psp_anim_skb_extract_translate(HeaderT* data, uint32_t bone,
                                                     Vec3T* tran_array, int32_t max_tran)
{
    if (!data || !tran_array || max_tran <= 0 || data->TimeCount < 2 ||
        data->KeyCount == 0 || bone >= data->BoneCount)
    {
        if (tran_array && max_tran > 0)
        {
            tran_array[0].x = 0.0f;
            tran_array[0].y = 0.0f;
            tran_array[0].z = 0.0f;
            return 1;
        }
        return 0;
    }

    const uint32_t tcount = (uint32_t)data->TimeCount;
    const uint32_t bcount = (uint32_t)data->BoneCount;
    const uint32_t kcount = (uint32_t)data->KeyCount;
    KeyT* keys = (KeyT*)(data + 1);
    float* times = (float*)(keys + kcount);
    uint16_t* offsets = (uint16_t*)(times + tcount);

    const uint32_t keyfirst = (uint32_t)offsets[bone];
    uint32_t keylast = (uint32_t)offsets[bone + (tcount - 2u) * bcount] + 1u;
    if (keylast >= kcount) keylast = kcount - 1u;

    int32_t tran_found = 0;
    int32_t last_time = -1;
    for (uint32_t i = keyfirst; i <= keylast && tran_found < max_tran; ++i)
    {
        uint32_t tidx = (uint32_t)keys[i].TimeIndex;
        if (tidx >= tcount) tidx = tcount - 1u;
        const int32_t curr_time = (int32_t)(30.0f * times[tidx]);
        const float tx = data->Scale[0] * (float)keys[i].Tran[0];
        const float ty = data->Scale[1] * (float)keys[i].Tran[1];
        const float tz = data->Scale[2] * (float)keys[i].Tran[2];

        if (last_time >= 0 && curr_time > last_time + 1)
        {
            const Vec3T prev = tran_array[tran_found - 1];
            const int32_t span = curr_time - last_time;
            for (int32_t j = 1; j < span && tran_found < max_tran; ++j)
            {
                const float lerp = (float)j / (float)span;
                tran_array[tran_found].x = prev.x + lerp * (tx - prev.x);
                tran_array[tran_found].y = prev.y + lerp * (ty - prev.y);
                tran_array[tran_found].z = prev.z + lerp * (tz - prev.z);
                ++tran_found;
            }
        }
        if (last_time != curr_time && tran_found < max_tran)
        {
            tran_array[tran_found].x = tx;
            tran_array[tran_found].y = ty;
            tran_array[tran_found].z = tz;
            ++tran_found;
        }
        last_time = curr_time;
        keys[i].Tran[0] = 0;
        keys[i].Tran[1] = 0;
        keys[i].Tran[2] = 0;
    }
    if (tran_found == 0 && max_tran > 0)
    {
        tran_array[0].x = 0.0f;
        tran_array[0].y = 0.0f;
        tran_array[0].z = 0.0f;
        return 1;
    }
    return tran_found;
}

static inline int16_t psp_anim_skb_clamp_s16(float value)
{
    if (!(value == value)) return 0; // NaN guard
    const float rounded = (value >= 0.0f) ? (value + 0.5f) : (value - 0.5f);
    if (rounded < -32767.0f) return -32767;
    if (rounded > 32767.0f) return 32767;
    return (int16_t)(int32_t)rounded;
}

template <typename HeaderT, typename KeyT>
static inline void psp_anim_skb_adjust_translate(HeaderT* data, uint32_t bone,
                                                 const float* start_tran, const float* end_tran)
{
    if (!data || !start_tran || !end_tran || data->TimeCount < 2 ||
        data->KeyCount == 0 || bone >= data->BoneCount)
    {
        return;
    }

    const uint32_t tcount = (uint32_t)data->TimeCount;
    const uint32_t bcount = (uint32_t)data->BoneCount;
    const uint32_t kcount = (uint32_t)data->KeyCount;
    KeyT* keys = (KeyT*)(data + 1);
    float* times = (float*)(keys + kcount);
    uint16_t* offsets = (uint16_t*)(times + tcount);

    const uint32_t keyfirst = (uint32_t)offsets[bone];
    uint32_t keylast = (uint32_t)offsets[bone + (tcount - 2u) * bcount] + 1u;
    if (keylast >= kcount) keylast = kcount - 1u;
    if (keyfirst > keylast) return;

    const float timefirst = times[0];
    const float timelast = times[tcount - 1u];
    const float timespan = timelast - timefirst;
    const float inv_timespan = (fabsf(timespan) > 1e-12f) ? (1.0f / timespan) : 0.0f;

    const bool active[3] = {
        start_tran[0] != 0.0f || end_tran[0] != 0.0f,
        start_tran[1] != 0.0f || end_tran[1] != 0.0f,
        start_tran[2] != 0.0f || end_tran[2] != 0.0f
    };
    if (!active[0] && !active[1] && !active[2]) return;

    float oldmax[3] = { 0.0f, 0.0f, 0.0f };
    float newmax[3] = { 0.0f, 0.0f, 0.0f };

    for (uint32_t i = 0; i < kcount; ++i)
    {
        uint32_t tidx = (uint32_t)keys[i].TimeIndex;
        if (tidx >= tcount) tidx = tcount - 1u;
        const float frac = (times[tidx] - timefirst) * inv_timespan;
        const bool in_bone = (i >= keyfirst && i <= keylast);
        for (uint32_t idx = 0; idx < 3u; ++idx)
        {
            if (!active[idx]) continue;
            float pos = data->Scale[idx] * (float)keys[i].Tran[idx];
            const float apos = fabsf(pos);
            if (apos > oldmax[idx]) oldmax[idx] = apos;

            if (in_bone)
            {
                pos += start_tran[idx] + (end_tran[idx] - start_tran[idx]) * frac;
                const float anpos = fabsf(pos);
                if (anpos > newmax[idx]) newmax[idx] = anpos;
            }
        }
    }

    float out_scale[3] = { data->Scale[0], data->Scale[1], data->Scale[2] };
    float factor[3] = { 0.0f, 0.0f, 0.0f };
    for (uint32_t idx = 0; idx < 3u; ++idx)
    {
        if (!active[idx]) continue;
        if (newmax[idx] > oldmax[idx])
        {
            if (oldmax[idx] > 1e-12f && fabsf(data->Scale[idx]) > 1e-12f)
            {
                out_scale[idx] = data->Scale[idx] * (newmax[idx] / oldmax[idx]);
            }
            else if (fabsf(data->Scale[idx]) > 1e-12f &&
                     newmax[idx] <= 32767.0f * fabsf(data->Scale[idx]))
            {
                out_scale[idx] = data->Scale[idx];
            }
            else
            {
                out_scale[idx] = newmax[idx] / 32767.0f;
            }
        }
        else
        {
            out_scale[idx] = data->Scale[idx];
        }
        const float min_scale = newmax[idx] / 32767.0f;
        if (fabsf(out_scale[idx]) < min_scale)
        {
            out_scale[idx] = (out_scale[idx] < 0.0f) ? -min_scale : min_scale;
        }
        factor[idx] = (fabsf(out_scale[idx]) > 1e-12f) ? (1.0f / out_scale[idx]) : 0.0f;
    }

    for (uint32_t i = 0; i < kcount; ++i)
    {
        uint32_t tidx = (uint32_t)keys[i].TimeIndex;
        if (tidx >= tcount) tidx = tcount - 1u;
        const float frac = (times[tidx] - timefirst) * inv_timespan;
        const bool in_bone = (i >= keyfirst && i <= keylast);
        for (uint32_t idx = 0; idx < 3u; ++idx)
        {
            if (!active[idx]) continue;
            if (in_bone)
            {
                const float delta = start_tran[idx] + (end_tran[idx] - start_tran[idx]) * frac;
                const float val = factor[idx] * (data->Scale[idx] * (float)keys[i].Tran[idx] + delta);
                keys[i].Tran[idx] = psp_anim_skb_clamp_s16(val);
            }
            else if (data->Scale[idx] != out_scale[idx])
            {
                const float val = (data->Scale[idx] * (float)keys[i].Tran[idx]) * factor[idx];
                keys[i].Tran[idx] = psp_anim_skb_clamp_s16(val);
            }
        }
    }

    for (uint32_t idx = 0; idx < 3u; ++idx)
    {
        if (active[idx])
        {
            data->Scale[idx] = out_scale[idx];
        }
    }
}
