#ifndef PSP_CULL_CACHE_H
#define PSP_CULL_CACHE_H

#include <stdint.h>
#include <string.h>

// Direct-mapped per-epoch cache for iModelCull() -> iModelRender().
// Eliminates redundant 3x-4x bounding-sphere transforms, sqrtf(), and
// RwCameraFrustumTestSphere() calls (xEntRender -> xModelBucket_Add ->
// xModelRenderSingle -> psp_gu_render_atomic_ex) within the same render epoch.
// Zero heap allocations; automatically invalidated on epoch, camera, or matrix changes.
struct PspCullCacheSphere
{
    float cx, cy, cz, r;
};

enum PspCullResult
{
    PSP_CULL_OUTSIDE = 0,
    PSP_CULL_BOUNDARY = 1,
    PSP_CULL_INSIDE = 2
};

struct PspCullCacheEntry
{
    uint32_t rot_hash; // 32-bit FNV-1a over all 9 rotation/scale floats (3x3), zero 64-bit mul
    uint32_t epoch;
    const void* cam;
    const void* model;
    const void* mat;
    float px, py, pz;
    PspCullCacheSphere world_sphere;
    int cull_result; // PspCullResult
};

struct PspModelCullCache
{
    // 2-way set-associative (256 sets x 2 ways = 512 entries = 24 KiB; 48 B/entry)
    // covers dense scenes (BB01/GL03/SM01 with 300-450 models) without pre_cls=-2 misses,
    // while preferring to evict PSP_CULL_OUTSIDE entries before visible INSIDE/BOUNDARY entries.
    enum { kSets = 256, kMask = kSets - 1, kWays = 2, kSlots = kSets * kWays };

    uint32_t active_epoch;
    uint32_t hits;
    uint32_t misses;
    uint8_t next_way[kSets];
    PspCullCacheEntry entries[kSlots];

    void reset(uint32_t epoch)
    {
        // Entries carry their own epoch tag; only zero the table on 32-bit wraparound.
        if (epoch < active_epoch)
        {
            for (unsigned i = 0; i < kSlots; ++i)
            {
                entries[i].epoch = 0;
                entries[i].model = NULL;
            }
        }
        active_epoch = epoch;
    }

    static unsigned set_for(const void* model, const void* mat)
    {
        // RwMatrix is 64 B (bit 6+), RpAtomic is >= 16 B (bit 4+): shifting mat by 6
        // spreads consecutive 64 B matrix slots evenly across all 256 sets.
        const uint32_t a = (uint32_t)(uintptr_t)model;
        const uint32_t b = (uint32_t)(uintptr_t)mat;
        const uint32_t h = (a >> 4) ^ (b >> 6) ^ (a >> 12) ^ (b >> 14);
        return (unsigned)(h & kMask);
    }

    static inline void fnv_mix_f32(uint32_t& h, float v)
    {
        uint32_t bits = 0u;
        memcpy(&bits, &v, sizeof(bits));
        // Normalize -0.0f to +0.0f so equivalent matrices hash identically.
        if (bits == 0x80000000u) bits = 0u;
        // Fold sign bit down before multiply so (+sin, -sin) vs (-sin, +sin)
        // rotation pairs never cancel in bit 31 under mod-2^32 multiplication.
        h ^= bits ^ (bits >> 16);
        h *= 2654435761u;
        h ^= (h >> 13);
    }

    static uint32_t hash_rot3x3(float rx, float uy, float az,
                                float ry = 0.0f, float rz = 0.0f, float ux = 0.0f,
                                float uz = 0.0f, float ax = 0.0f, float ay = 0.0f)
    {
        uint32_t h = 2166136261u;
        fnv_mix_f32(h, rx);
        fnv_mix_f32(h, ry);
        fnv_mix_f32(h, rz);
        fnv_mix_f32(h, ux);
        fnv_mix_f32(h, uy);
        fnv_mix_f32(h, uz);
        fnv_mix_f32(h, ax);
        fnv_mix_f32(h, ay);
        fnv_mix_f32(h, az);
        return h;
    }

    static bool mat_matches(const PspCullCacheEntry& e,
                            uint32_t rot_hash,
                            float px, float py, float pz)
    {
        return e.rot_hash == rot_hash &&
               e.px == px && e.py == py && e.pz == pz;
    }

    bool lookup_hashed(uint32_t epoch, const void* cam, const void* model, const void* mat,
                       uint32_t rhash, float px, float py, float pz,
                       int& out_frustum, PspCullCacheSphere& out_sphere)
    {
        if (epoch == 0 || !cam || !model) return false;
        if (epoch != active_epoch)
        {
            reset(epoch);
            return false;
        }
        const unsigned base = set_for(model, mat) * kWays;
        for (unsigned w = 0; w < kWays; ++w)
        {
            const PspCullCacheEntry& e = entries[base + w];
            if (e.epoch == epoch && e.cam == cam && e.model == model && e.mat == mat &&
                mat_matches(e, rhash, px, py, pz))
            {
                out_frustum = e.cull_result;
                out_sphere = e.world_sphere;
                ++hits;
                return true;
            }
        }
        return false;
    }

    // Returns true on hit and populates out_frustum and out_sphere.
    bool lookup(uint32_t epoch, const void* cam, const void* model, const void* mat,
                float rx, float uy, float az, float px, float py, float pz,
                int& out_frustum, PspCullCacheSphere& out_sphere,
                float ry = 0.0f, float rz = 0.0f, float ux = 0.0f,
                float uz = 0.0f, float ax = 0.0f, float ay = 0.0f)
    {
        if (epoch == 0 || !cam || !model) return false;
        if (epoch != active_epoch)
        {
            reset(epoch);
            return false;
        }
        const uint32_t rhash = hash_rot3x3(rx, uy, az, ry, rz, ux, uz, ax, ay);
        return lookup_hashed(epoch, cam, model, mat, rhash, px, py, pz, out_frustum, out_sphere);
    }

    // Lightweight lookup for iModelRender -> psp_gu_render_atomic_ex pre_sphere_cls:
    // returns 1 if INSIDE, 0 if BOUNDARY, -1 on miss or OUTSIDE.
    // Overload with out_sphere restores the cached instance worldBoundingSphere on shared atomics.
    int lookup_pre_cls(uint32_t epoch, const void* cam, const void* model, const void* mat,
                       float rx, float uy, float az, float px, float py, float pz,
                       PspCullCacheSphere* out_sphere,
                       float ry = 0.0f, float rz = 0.0f, float ux = 0.0f,
                       float uz = 0.0f, float ax = 0.0f, float ay = 0.0f) const
    {
        if (epoch == 0 || epoch != active_epoch || !cam || !model) return -1;
        const uint32_t rhash = hash_rot3x3(rx, uy, az, ry, rz, ux, uz, ax, ay);
        const unsigned base = set_for(model, mat) * kWays;
        for (unsigned w = 0; w < kWays; ++w)
        {
            const PspCullCacheEntry& e = entries[base + w];
            if (e.epoch == epoch && e.cam == cam && e.model == model && e.mat == mat &&
                mat_matches(e, rhash, px, py, pz))
            {
                if (e.cull_result == PSP_CULL_INSIDE || e.cull_result == PSP_CULL_BOUNDARY)
                {
                    if (out_sphere) *out_sphere = e.world_sphere;
                    return (e.cull_result == PSP_CULL_INSIDE) ? 1 : 0;
                }
                return -1;
            }
        }
        return -1;
    }

    int lookup_pre_cls(uint32_t epoch, const void* cam, const void* model, const void* mat,
                       float rx, float uy, float az, float px, float py, float pz) const
    {
        return lookup_pre_cls(epoch, cam, model, mat, rx, uy, az, px, py, pz, NULL);
    }

    void store_hashed(uint32_t epoch, const void* cam, const void* model, const void* mat,
                      uint32_t rhash, float px, float py, float pz,
                      int cull_result, const PspCullCacheSphere& world_sphere)
    {
        if (epoch == 0 || !cam || !model) return;
        if (epoch != active_epoch)
        {
            reset(epoch);
        }
        const unsigned set = set_for(model, mat);
        const unsigned base = set * kWays;
        unsigned target = base;
        if (entries[base].epoch == epoch && entries[base].cam == cam &&
            entries[base].model == model && entries[base].mat == mat)
        {
            target = base;
        }
        else if (entries[base + 1].epoch == epoch && entries[base + 1].cam == cam &&
                 entries[base + 1].model == model && entries[base + 1].mat == mat)
        {
            target = base + 1;
        }
        else if (entries[base].epoch != epoch)
        {
            target = base;
        }
        else if (entries[base + 1].epoch != epoch)
        {
            target = base + 1;
        }
        else if (entries[base].cull_result == PSP_CULL_OUTSIDE &&
                 entries[base + 1].cull_result != PSP_CULL_OUTSIDE)
        {
            target = base;
        }
        else if (entries[base + 1].cull_result == PSP_CULL_OUTSIDE &&
                 entries[base].cull_result != PSP_CULL_OUTSIDE)
        {
            target = base + 1;
        }
        else
        {
            const unsigned w = next_way[set] & 1u;
            next_way[set] = (uint8_t)(w ^ 1u);
            target = base + w;
        }
        PspCullCacheEntry& e = entries[target];
        e.epoch = epoch;
        e.cam = cam;
        e.model = model;
        e.mat = mat;
        e.rot_hash = rhash;
        e.px = px;
        e.py = py;
        e.pz = pz;
        e.world_sphere = world_sphere;
        e.cull_result = cull_result;
        ++misses;
    }

    void store(uint32_t epoch, const void* cam, const void* model, const void* mat,
               float rx, float uy, float az, float px, float py, float pz,
               int cull_result, const PspCullCacheSphere& world_sphere,
               float ry = 0.0f, float rz = 0.0f, float ux = 0.0f,
               float uz = 0.0f, float ax = 0.0f, float ay = 0.0f)
    {
        if (epoch == 0 || !cam || !model) return;
        const uint32_t rhash = hash_rot3x3(rx, uy, az, ry, rz, ux, uz, ax, ay);
        store_hashed(epoch, cam, model, mat, rhash, px, py, pz, cull_result, world_sphere);
    }
};

#endif // PSP_CULL_CACHE_H
