#ifndef BFBB_PSP_BONE_CACHE_H
#define BFBB_PSP_BONE_CACHE_H

#include <stdint.h>
#include <string.h>

// Exact cross-frame skin bone matrix cache (16 slots x <=12 bones, 13.25 KiB < 16 KiB L1 D-cache).
// Larger tables (e.g. 32 x 48 = 100 KiB) were measured on PSP-3000 to evict L1 D-cache and regress
// rbop/skin by +1.0..+1.5 ms vs fast VFPU/scalar matmul. Uses native 32-bit Allegrex arithmetic
// (zero 64-bit software multiply) to hash all 12 affine floats (right, up, at, pos -- excluding
// flags/pad) of every cached bone so reuse ONLY occurs when every required hierarchy matrix matches.

enum { PSP_BONE_CACHE_SLOTS = 16, PSP_BONE_CACHE_MAX_BONES = 12 };

template <typename PspMatT>
struct PspBoneCacheSlot
{
    const void* hier;
    const void* inv;
    uint32_t num_bones;
    uint32_t epoch;
    uint32_t wrap_gen;
    uint64_t mask;
    uint32_t src_hash[PSP_BONE_CACHE_MAX_BONES];
    PspMatT mats[PSP_BONE_CACHE_MAX_BONES];
};

static inline uint32_t psp_bone_norm_f32_bits(float v)
{
    uint32_t b = 0u;
    memcpy(&b, &v, sizeof(b));
    return (b & 0x7FFFFFFFu) ? b : 0u;
}

static inline uint32_t psp_bone_mix32(uint32_t h, uint32_t x)
{
    x *= 0xCC9E2D51u;
    x = (x << 15) | (x >> 17);
    x *= 0x1B873593u;
    h ^= x;
    h = (h << 13) | (h >> 19);
    return h * 5u + 0xE6546B64u;
}

// Fast 12-float exact affine hash: avoids 36x multu per bone on MIPS Allegrex
// while still mixing every bit of right/up/at/pos (excluding flags/pad).
template <typename RwMatT>
static inline uint32_t psp_bone_cache_hash_rw(const RwMatT& src)
{
    uint32_t h1 = 0x9E3779B9u;
    uint32_t h2 = 0x85EBCA6Bu;
    uint32_t w;
    w = psp_bone_norm_f32_bits(src.right.x); h1 = ((h1 << 5) | (h1 >> 27)) ^ w; h2 += w;
    w = psp_bone_norm_f32_bits(src.right.y); h1 = ((h1 << 5) | (h1 >> 27)) ^ w; h2 = ((h2 << 7) | (h2 >> 25)) + w;
    w = psp_bone_norm_f32_bits(src.right.z); h1 = ((h1 << 5) | (h1 >> 27)) ^ w; h2 ^= w;
    w = psp_bone_norm_f32_bits(src.up.x);    h1 = ((h1 << 5) | (h1 >> 27)) ^ w; h2 += w;
    w = psp_bone_norm_f32_bits(src.up.y);    h1 = ((h1 << 5) | (h1 >> 27)) ^ w; h2 = ((h2 << 7) | (h2 >> 25)) + w;
    w = psp_bone_norm_f32_bits(src.up.z);    h1 = ((h1 << 5) | (h1 >> 27)) ^ w; h2 ^= w;
    w = psp_bone_norm_f32_bits(src.at.x);    h1 = ((h1 << 5) | (h1 >> 27)) ^ w; h2 += w;
    w = psp_bone_norm_f32_bits(src.at.y);    h1 = ((h1 << 5) | (h1 >> 27)) ^ w; h2 = ((h2 << 7) | (h2 >> 25)) + w;
    w = psp_bone_norm_f32_bits(src.at.z);    h1 = ((h1 << 5) | (h1 >> 27)) ^ w; h2 ^= w;
    w = psp_bone_norm_f32_bits(src.pos.x);   h1 = ((h1 << 5) | (h1 >> 27)) ^ w; h2 += w;
    w = psp_bone_norm_f32_bits(src.pos.y);   h1 = ((h1 << 5) | (h1 >> 27)) ^ w; h2 = ((h2 << 7) | (h2 >> 25)) + w;
    w = psp_bone_norm_f32_bits(src.pos.z);   h1 = ((h1 << 5) | (h1 >> 27)) ^ w; h2 ^= w;
    return psp_bone_mix32(h1, h2);
}

static inline unsigned psp_bone_cache_slot_index(const void* hier)
{
    return (unsigned)((((uintptr_t)hier >> 6) ^ ((uintptr_t)hier >> 12)) &
                      (PSP_BONE_CACHE_SLOTS - 1u));
}

template <typename PspMatT, typename RwMatT>
static inline uint64_t psp_bone_cache_match_mask(const PspBoneCacheSlot<PspMatT>& slot,
                                                 const RwMatT* hier_mats,
                                                 const void* inv_binds,
                                                 uint32_t num_bones,
                                                 uint32_t wrap_gen,
                                                 uint64_t need_mask)
{
    if (!hier_mats || !inv_binds || num_bones == 0u || num_bones > PSP_BONE_CACHE_MAX_BONES)
        return 0ULL;
    if (slot.epoch == 0u || slot.wrap_gen != wrap_gen ||
        slot.hier != hier_mats || slot.inv != inv_binds || slot.num_bones != num_bones)
        return 0ULL;
    const uint64_t cand = slot.mask & need_mask;
    if (cand == 0ULL) return 0ULL;
    uint64_t hit = 0ULL;
    for (uint32_t b = 0u; b < num_bones; ++b)
    {
        const uint64_t bit = (uint64_t)1u << b;
        if (!(cand & bit)) continue;
        if (psp_bone_cache_hash_rw(hier_mats[b]) == slot.src_hash[b])
            hit |= bit;
    }
    return hit;
}

template <typename PspMatT, typename RwMatT>
static inline void psp_bone_cache_store_bones(PspBoneCacheSlot<PspMatT>& slot,
                                              const RwMatT* hier_mats,
                                              const void* inv_binds,
                                              uint32_t num_bones,
                                              uint32_t wrap_gen,
                                              uint32_t new_epoch,
                                              uint64_t store_mask,
                                              const PspMatT* computed_mats)
{
    if (!hier_mats || !inv_binds || !computed_mats ||
        num_bones == 0u || num_bones > PSP_BONE_CACHE_MAX_BONES || store_mask == 0ULL)
        return;

    const bool same_key = (slot.epoch != 0u && slot.wrap_gen == wrap_gen &&
                           slot.hier == hier_mats && slot.inv == inv_binds &&
                           slot.num_bones == num_bones);
    if (!same_key)
    {
        slot.hier = hier_mats;
        slot.inv = inv_binds;
        slot.num_bones = num_bones;
        slot.mask = 0ULL;
    }
    for (uint32_t b = 0u; b < num_bones; ++b)
    {
        const uint64_t bit = (uint64_t)1u << b;
        if (!(store_mask & bit)) continue;
        slot.src_hash[b] = psp_bone_cache_hash_rw(hier_mats[b]);
        slot.mats[b] = computed_mats[b];
    }
    slot.mask |= store_mask;
    slot.epoch = new_epoch;
    slot.wrap_gen = wrap_gen;
}

#endif // BFBB_PSP_BONE_CACHE_H
