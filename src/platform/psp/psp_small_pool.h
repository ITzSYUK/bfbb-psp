#ifndef BFBB_PSP_SMALL_POOL_H
#define BFBB_PSP_SMALL_POOL_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Fixed 2.25 MiB segregated page pool for small allocations (total <= 2048 B,
 * 16-byte aligned) reserved once at startup to eliminate newlib heap
 * fragmentation and malloc fallback churn across long sessions (Plan §6.4).
 *
 * Pages are 4 KiB each (576 pages = 2304 KiB) and dynamically assigned to any
 * of 7 power-of-two size classes (32..2048 B). When a page's last live slot is
 * freed, the page is immediately reclaimed into the free-page stack so classes
 * never starve across scene changes. Overflow falls back cleanly to heap. */

#define PSP_SMALL_POOL_PAGE_SHIFT 12u
#define PSP_SMALL_POOL_PAGE_BYTES (1u << PSP_SMALL_POOL_PAGE_SHIFT) /* 4096 */
#define PSP_SMALL_POOL_PAGES      576u                              /* 2.25 MiB */
#define PSP_SMALL_POOL_BYTES      (PSP_SMALL_POOL_PAGES * PSP_SMALL_POOL_PAGE_BYTES)
#define PSP_SMALL_POOL_CLASSES    7u
#define PSP_SMALL_POOL_MAX_TOTAL  2048u
#define PSP_SMALL_POOL_NONE       0xFFFFu

typedef struct PspSmallPageMeta {
    uint16_t free_head;
    uint16_t used_count;
    int16_t prev_partial;
    int16_t next_partial;
    uint8_t cls;
    uint8_t in_partial;
    uint16_t pad;
} PspSmallPageMeta;

typedef struct PspSmallPool {
    uint8_t *base;
    size_t total_bytes;
    int enabled;
    PspSmallPageMeta pages[PSP_SMALL_POOL_PAGES];
    uint16_t free_pages[PSP_SMALL_POOL_PAGES];
    uint16_t free_page_count;
    int16_t partial_head[PSP_SMALL_POOL_CLASSES];
    uint32_t alloc_hits;
    uint32_t alloc_fallbacks;
    uint32_t live_slots;
    uint32_t peak_slots;
    uint32_t pages_used;
    uint32_t pages_peak;
} PspSmallPool;

static inline unsigned psp_small_pool_class_shift(unsigned cls)
{
    return 5u + cls; /* 32, 64, 128, 256, 512, 1024, 2048 */
}

static inline unsigned psp_small_pool_class_for_total(size_t total_bytes)
{
    if (total_bytes <= 32u) return 0u;
    if (total_bytes <= 64u) return 1u;
    if (total_bytes <= 128u) return 2u;
    if (total_bytes <= 256u) return 3u;
    if (total_bytes <= 512u) return 4u;
    if (total_bytes <= 1024u) return 5u;
    if (total_bytes <= 2048u) return 6u;
    return PSP_SMALL_POOL_CLASSES;
}

static inline void psp_small_pool_init(PspSmallPool *pool, void *backing_4k_aligned, size_t bytes)
{
    unsigned i;
    memset(pool, 0, sizeof(*pool));
    for (i = 0; i < PSP_SMALL_POOL_CLASSES; ++i)
        pool->partial_head[i] = -1;
    if (!backing_4k_aligned || bytes < PSP_SMALL_POOL_BYTES) {
        pool->enabled = 0;
        return;
    }
    pool->base = (uint8_t *)backing_4k_aligned;
    pool->total_bytes = PSP_SMALL_POOL_BYTES;
    pool->enabled = 1;
    for (i = 0; i < PSP_SMALL_POOL_PAGES; ++i) {
        pool->pages[i].free_head = PSP_SMALL_POOL_NONE;
        pool->pages[i].used_count = 0;
        pool->pages[i].prev_partial = -1;
        pool->pages[i].next_partial = -1;
        pool->pages[i].cls = 0xFFu;
        pool->pages[i].in_partial = 0;
        pool->free_pages[i] = (uint16_t)(PSP_SMALL_POOL_PAGES - 1u - i);
    }
    pool->free_page_count = PSP_SMALL_POOL_PAGES;
}

static inline void psp_small_pool_link_partial(PspSmallPool *pool, int16_t pidx, unsigned cls)
{
    PspSmallPageMeta *m = &pool->pages[pidx];
    int16_t old_head = pool->partial_head[cls];
    if (m->in_partial) return;
    m->prev_partial = -1;
    m->next_partial = old_head;
    if (old_head >= 0) pool->pages[old_head].prev_partial = pidx;
    pool->partial_head[cls] = pidx;
    m->in_partial = 1;
}

static inline void psp_small_pool_unlink_partial(PspSmallPool *pool, int16_t pidx, unsigned cls)
{
    PspSmallPageMeta *m = &pool->pages[pidx];
    if (!m->in_partial) return;
    if (m->prev_partial >= 0) pool->pages[m->prev_partial].next_partial = m->next_partial;
    else if (pool->partial_head[cls] == pidx) pool->partial_head[cls] = m->next_partial;
    if (m->next_partial >= 0) pool->pages[m->next_partial].prev_partial = m->prev_partial;
    m->prev_partial = -1;
    m->next_partial = -1;
    m->in_partial = 0;
}

static inline void *psp_small_pool_alloc(PspSmallPool *pool, size_t total_bytes)
{
    unsigned cls;
    int16_t pidx;
    PspSmallPageMeta *m;
    uint8_t *page_ptr;
    unsigned shift, stride, slot_idx;
    uint16_t next_slot;

    if (!pool->enabled || total_bytes == 0u || total_bytes > PSP_SMALL_POOL_MAX_TOTAL)
        return NULL;
    cls = psp_small_pool_class_for_total(total_bytes);
    if (cls >= PSP_SMALL_POOL_CLASSES) return NULL;

    shift = psp_small_pool_class_shift(cls);
    stride = 1u << shift;
    pidx = pool->partial_head[cls];
    if (pidx < 0) {
        unsigned slots, s;
        if (pool->free_page_count == 0u) {
            ++pool->alloc_fallbacks;
            return NULL;
        }
        pidx = (int16_t)pool->free_pages[--pool->free_page_count];
        m = &pool->pages[pidx];
        m->cls = (uint8_t)cls;
        m->used_count = 0;
        m->free_head = 0;
        page_ptr = pool->base + ((size_t)pidx << PSP_SMALL_POOL_PAGE_SHIFT);
        slots = PSP_SMALL_POOL_PAGE_BYTES >> shift;
        for (s = 0; s < slots; ++s) {
            uint16_t nxt = (s + 1u < slots) ? (uint16_t)(s + 1u) : (uint16_t)PSP_SMALL_POOL_NONE;
            memcpy(page_ptr + ((size_t)s << shift), &nxt, sizeof(nxt));
        }
        psp_small_pool_link_partial(pool, pidx, cls);
        ++pool->pages_used;
        if (pool->pages_used > pool->pages_peak) pool->pages_peak = pool->pages_used;
    }

    m = &pool->pages[pidx];
    slot_idx = m->free_head;
    if (slot_idx == PSP_SMALL_POOL_NONE) {
        ++pool->alloc_fallbacks;
        return NULL;
    }
    page_ptr = pool->base + ((size_t)pidx << PSP_SMALL_POOL_PAGE_SHIFT);
    memcpy(&next_slot, page_ptr + ((size_t)slot_idx << shift), sizeof(next_slot));
    m->free_head = next_slot;
    ++m->used_count;
    if (m->free_head == PSP_SMALL_POOL_NONE) {
        psp_small_pool_unlink_partial(pool, pidx, cls);
    }
    ++pool->alloc_hits;
    ++pool->live_slots;
    if (pool->live_slots > pool->peak_slots) pool->peak_slots = pool->live_slots;
    (void)stride;
    return page_ptr + ((size_t)slot_idx << shift);
}

static inline int psp_small_pool_owns(const PspSmallPool *pool, const void *ptr)
{
    uintptr_t base, p;
    if (!pool->enabled || !pool->base || !ptr) return 0;
    base = (uintptr_t)pool->base;
    p = (uintptr_t)ptr;
    return (p >= base) && ((p - base) < pool->total_bytes);
}

static inline int psp_small_pool_free(PspSmallPool *pool, void *ptr)
{
    uintptr_t off;
    int16_t pidx;
    PspSmallPageMeta *m;
    unsigned cls, shift, slot_idx;
    uint16_t old_head;

    if (!psp_small_pool_owns(pool, ptr)) return 0;
    off = (uintptr_t)ptr - (uintptr_t)pool->base;
    pidx = (int16_t)(off >> PSP_SMALL_POOL_PAGE_SHIFT);
    m = &pool->pages[pidx];
    cls = m->cls;
    if (cls >= PSP_SMALL_POOL_CLASSES || m->used_count == 0u) return 1;

    shift = psp_small_pool_class_shift(cls);
    slot_idx = (unsigned)((off & (PSP_SMALL_POOL_PAGE_BYTES - 1u)) >> shift);
    old_head = m->free_head;
    memcpy(ptr, &old_head, sizeof(old_head));
    m->free_head = (uint16_t)slot_idx;
    --m->used_count;
    if (pool->live_slots > 0u) --pool->live_slots;

    if (m->used_count == 0u) {
        psp_small_pool_unlink_partial(pool, pidx, cls);
        m->cls = 0xFFu;
        m->free_head = PSP_SMALL_POOL_NONE;
        pool->free_pages[pool->free_page_count++] = (uint16_t)pidx;
        if (pool->pages_used > 0u) --pool->pages_used;
    } else if (!m->in_partial) {
        psp_small_pool_link_partial(pool, pidx, cls);
    }
    return 1;
}

#ifdef __cplusplus
}
#endif

#endif /* BFBB_PSP_SMALL_POOL_H */
