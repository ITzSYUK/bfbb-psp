#ifndef BFBB_PSP_ASYNC_LOG_H
#define BFBB_PSP_ASYNC_LOG_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Pure C99 ping-pong buffer state machine for the 2-channel async log writer
 * (frames.csv + diagnostic.log). All state transitions are O(1) and execute
 * under the fast log_sema (< 5 us), while Memory Stick I/O (<= 8 KiB chunks
 * under MsIoGuard) executes strictly outside log_sema on bfbb_flog (0x1F).
 *
 * Zero .bss buffer footprint: callers allocate 2 * PSP_ASYNC_LOG_BUF_BYTES
 * from heap at init, pass buf0/buf1 here, and free them after writer exit. */

#define PSP_ASYNC_LOG_BUF_BYTES    16384u
#define PSP_ASYNC_LOG_CHUNK_BYTES  8192u

/* Bitmask returned by psp_async_log_append(). */
#define PSP_ASYNC_LOG_RES_OK       0u
#define PSP_ASYNC_LOG_RES_WAKE     1u
#define PSP_ASYNC_LOG_RES_DROPPED  2u

typedef struct PspAsyncLogChan {
    uint8_t *buf[2];
    uint32_t cap;
    uint32_t len[2];
    uint32_t write_off[2];
    uint32_t slot_seq[2];
    uint32_t next_seq;
    uint32_t slot_flush_gen[2];
    uint32_t flush_gen;
    uint32_t flushed_gen;
    uint32_t dropped_rows;
    uint32_t dropped_bytes;
    uint32_t writes;
    uint32_t max_write_us;
    uint64_t bytes_written;
    uint8_t active;
    uint8_t pending[2];
    uint8_t writing[2];
    uint8_t slot_has_flush[2];
    uint8_t enabled;
    uint8_t flush_req;
} PspAsyncLogChan;

typedef struct PspAsyncLogChunk {
    const uint8_t *ptr;
    uint32_t len;
    uint8_t slot;
    uint8_t valid;
} PspAsyncLogChunk;

static inline void psp_async_log_init(PspAsyncLogChan *ch, uint8_t *buf0, uint8_t *buf1, uint32_t cap)
{
    if (!ch) return;
    memset(ch, 0, sizeof(*ch));
    if (buf0 && buf1 && cap > 0u) {
        ch->buf[0] = buf0;
        ch->buf[1] = buf1;
        ch->cap = cap;
        ch->enabled = 1u;
    }
}

static inline void psp_async_log_disable(PspAsyncLogChan *ch)
{
    if (!ch) return;
    ch->enabled = 0u;
    ch->buf[0] = NULL;
    ch->buf[1] = NULL;
    ch->cap = 0u;
    ch->len[0] = ch->len[1] = 0u;
    ch->write_off[0] = ch->write_off[1] = 0u;
    ch->pending[0] = ch->pending[1] = 0u;
    ch->writing[0] = ch->writing[1] = 0u;
    ch->slot_has_flush[0] = ch->slot_has_flush[1] = 0u;
    ch->flush_req = 0u;
}

static inline int psp_async_log_is_flushed(const PspAsyncLogChan *ch, uint32_t target_gen)
{
    if (!ch || !ch->enabled) return 1;
    return (int32_t)(ch->flushed_gen - target_gen) >= 0 ? 1 : 0;
}

static inline int psp_async_log_has_pending(const PspAsyncLogChan *ch, int include_active)
{
    if (!ch || !ch->enabled) return 0;
    if (ch->writing[0] || ch->writing[1] || ch->pending[0] || ch->pending[1]) return 1;
    if ((include_active || ch->flush_req) && ch->len[ch->active & 1u] > 0u) return 1;
    return 0;
}

static inline void psp_async_log_tag_latest_pending(PspAsyncLogChan *ch, uint32_t target)
{
    int b0 = (ch->pending[0] || ch->writing[0]) ? 1 : 0;
    int b1 = (ch->pending[1] || ch->writing[1]) ? 1 : 0;
    uint8_t latest;
    if (b0 && b1) {
        latest = ((int32_t)(ch->slot_seq[0] - ch->slot_seq[1]) >= 0) ? 0u : 1u;
    } else if (b0) {
        latest = 0u;
    } else if (b1) {
        latest = 1u;
    } else {
        return;
    }
    ch->slot_has_flush[latest] = 1u;
    ch->slot_flush_gen[latest] = target;
}

/* Request immediate drain of all currently queued + active bytes.
 * Returns 1 if writer has data to drain (caller should wake and optionally
 * wait until psp_async_log_is_flushed(ch, *out_target_gen)), or 0 if already
 * completely flushed (or disabled). */
static inline int psp_async_log_request_flush(PspAsyncLogChan *ch, uint32_t *out_target_gen)
{
    uint8_t a, other;
    uint32_t target;

    if (!ch || !ch->enabled) {
        if (out_target_gen) *out_target_gen = ch ? ch->flushed_gen : 0u;
        return 0;
    }

    a = ch->active & 1u;
    other = (uint8_t)(a ^ 1u);
    if (!ch->pending[a] && !ch->writing[a] && ch->len[a] > 0u) {
        ch->pending[a] = 1u;
        ch->slot_seq[a] = ++ch->next_seq;
        if (!ch->pending[other] && !ch->writing[other]) {
            ch->active = other;
        }
    }

    if (!ch->pending[0] && !ch->pending[1] && !ch->writing[0] && !ch->writing[1]) {
        ch->flush_req = 0u;
        ch->flushed_gen = ch->flush_gen;
        if (out_target_gen) *out_target_gen = ch->flushed_gen;
        return 0;
    }

    target = ++ch->flush_gen;
    ch->flush_req = 1u;
    psp_async_log_tag_latest_pending(ch, target);
    if (out_target_gen) *out_target_gen = target;
    return 1;
}

/* Non-blocking producer append. Never waits for I/O; drops row when both
 * ping-pong slots are pending/writing. */
static inline uint32_t psp_async_log_append(PspAsyncLogChan *ch, const void *data, uint32_t len,
                                            int request_flush, uint32_t *out_flush_gen)
{
    uint8_t a, other;
    uint32_t res = PSP_ASYNC_LOG_RES_OK;

    if (!ch || !ch->enabled || !ch->buf[0] || !ch->buf[1] || !data || len == 0u || ch->cap == 0u) {
        if (out_flush_gen) *out_flush_gen = ch ? ch->flushed_gen : 0u;
        return PSP_ASYNC_LOG_RES_OK;
    }
    if (len > ch->cap) len = ch->cap;

    a = ch->active & 1u;
    other = (uint8_t)(a ^ 1u);

    if (ch->pending[a] || ch->writing[a]) {
        if (!ch->pending[other] && !ch->writing[other]) {
            ch->active = other;
            a = other;
            other = (uint8_t)(a ^ 1u);
        } else {
            ++ch->dropped_rows;
            ch->dropped_bytes += len;
            if (request_flush) {
                psp_async_log_request_flush(ch, out_flush_gen);
            } else if (out_flush_gen) {
                *out_flush_gen = ch->flushed_gen;
            }
            return PSP_ASYNC_LOG_RES_DROPPED | PSP_ASYNC_LOG_RES_WAKE;
        }
    }

    if (ch->len[a] + len > ch->cap) {
        ch->pending[a] = 1u;
        ch->slot_seq[a] = ++ch->next_seq;
        res |= PSP_ASYNC_LOG_RES_WAKE;
        if (!ch->pending[other] && !ch->writing[other]) {
            ch->active = other;
            a = other;
            other = (uint8_t)(a ^ 1u);
        } else {
            ++ch->dropped_rows;
            ch->dropped_bytes += len;
            if (request_flush) {
                psp_async_log_request_flush(ch, out_flush_gen);
            } else if (out_flush_gen) {
                *out_flush_gen = ch->flushed_gen;
            }
            return res | PSP_ASYNC_LOG_RES_DROPPED;
        }
    }

    memcpy(ch->buf[a] + ch->len[a], data, len);
    ch->len[a] += len;

    if (request_flush) {
        psp_async_log_request_flush(ch, out_flush_gen);
        res |= PSP_ASYNC_LOG_RES_WAKE;
    } else {
        if (out_flush_gen) *out_flush_gen = ch->flushed_gen;
        if (ch->len[a] == ch->cap) {
            ch->pending[a] = 1u;
            ch->slot_seq[a] = ++ch->next_seq;
            if (!ch->pending[other] && !ch->writing[other]) {
                ch->active = other;
            }
            res |= PSP_ASYNC_LOG_RES_WAKE;
        }
    }
    return res;
}

/* Writer-side claim of next <= max_chunk bytes to write outside log_sema.
 * Strict FIFO ordering between slot 0 and slot 1 via slot_seq. */
static inline int psp_async_log_begin_chunk(PspAsyncLogChan *ch, uint32_t max_chunk,
                                            int force_flush_active, PspAsyncLogChunk *out)
{
    uint8_t s;
    uint32_t rem, want;

    if (!out) return 0;
    out->ptr = NULL;
    out->len = 0u;
    out->slot = 0u;
    out->valid = 0u;

    if (!ch || !ch->enabled || !ch->buf[0] || !ch->buf[1]) return 0;

    if (ch->writing[0]) {
        s = 0u;
    } else if (ch->writing[1]) {
        s = 1u;
    } else if (ch->pending[0] && ch->pending[1]) {
        s = ((int32_t)(ch->slot_seq[0] - ch->slot_seq[1]) <= 0) ? 0u : 1u;
    } else if (ch->pending[0]) {
        s = 0u;
    } else if (ch->pending[1]) {
        s = 1u;
    } else if (force_flush_active || ch->flush_req) {
        uint8_t a = ch->active & 1u;
        if (ch->len[a] > 0u) {
            ch->pending[a] = 1u;
            ch->slot_seq[a] = ++ch->next_seq;
            ch->active = (uint8_t)(a ^ 1u);
            s = a;
        } else {
            ch->flush_req = 0u;
            ch->flushed_gen = ch->flush_gen;
            return 0;
        }
    } else {
        return 0;
    }

    if (ch->write_off[s] >= ch->len[s]) {
        ch->len[s] = 0u;
        ch->write_off[s] = 0u;
        ch->pending[s] = 0u;
        ch->writing[s] = 0u;
        if (ch->slot_has_flush[s]) {
            if ((int32_t)(ch->slot_flush_gen[s] - ch->flushed_gen) > 0) {
                ch->flushed_gen = ch->slot_flush_gen[s];
            }
            ch->slot_has_flush[s] = 0u;
        }
        return 0;
    }

    ch->writing[s] = 1u;
    rem = ch->len[s] - ch->write_off[s];
    want = (max_chunk > 0u && rem > max_chunk) ? max_chunk : rem;
    out->ptr = ch->buf[s] + ch->write_off[s];
    out->len = want;
    out->slot = s;
    out->valid = 1u;
    return 1;
}

/* Writer-side commit after sceIoWrite(). On error/0 (e.g. suspend), preserves
 * write_off[slot] and writing[slot] so remaining bytes are retried cleanly
 * after resume/reopen with zero byte loss. */
static inline void psp_async_log_finish_chunk(PspAsyncLogChan *ch, uint8_t slot,
                                              int32_t wrote_bytes, uint32_t write_us,
                                              int *out_slot_completed, int *out_flush_completed)
{
    int slot_done = 0;
    int flush_done = 0;

    if (out_slot_completed) *out_slot_completed = 0;
    if (out_flush_completed) *out_flush_completed = 0;
    if (!ch || slot >= 2u || !ch->writing[slot]) return;

    if (wrote_bytes > 0) {
        uint32_t w = (uint32_t)wrote_bytes;
        uint32_t rem = (ch->len[slot] > ch->write_off[slot])
                           ? (ch->len[slot] - ch->write_off[slot])
                           : 0u;
        if (w > rem) w = rem;
        ch->write_off[slot] += w;
        ++ch->writes;
        ch->bytes_written += (uint64_t)w;
        if (write_us > ch->max_write_us) ch->max_write_us = write_us;

        if (ch->write_off[slot] >= ch->len[slot]) {
            ch->len[slot] = 0u;
            ch->write_off[slot] = 0u;
            ch->pending[slot] = 0u;
            ch->writing[slot] = 0u;
            slot_done = 1;

            if (ch->slot_has_flush[slot]) {
                if ((int32_t)(ch->slot_flush_gen[slot] - ch->flushed_gen) > 0) {
                    ch->flushed_gen = ch->slot_flush_gen[slot];
                }
                ch->slot_has_flush[slot] = 0u;
                flush_done = 1;
            }

            if (!ch->pending[0] && !ch->pending[1] && !ch->writing[0] && !ch->writing[1]) {
                if ((int32_t)(ch->flushed_gen - ch->flush_gen) >= 0) {
                    ch->flush_req = 0u;
                } else if (ch->flush_req && ch->len[ch->active & 1u] == 0u) {
                    ch->flush_req = 0u;
                    ch->flushed_gen = ch->flush_gen;
                    flush_done = 1;
                }
            }
        }
    }

    if (out_slot_completed) *out_slot_completed = slot_done;
    if (out_flush_completed) *out_flush_completed = flush_done;
}

#ifdef __cplusplus
}
#endif

#endif /* BFBB_PSP_ASYNC_LOG_H */
