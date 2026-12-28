#ifndef BFBB_PSP_CACHE_HANDOFF_H
#define BFBB_PSP_CACHE_HANDOFF_H

// Non-owning cache handoffs, inspired by rust-psp cache.rs (MIT).
// The caller still owns allocation/lifetime and must fence before reuse/free.
// Independently implemented; see docs/TIMING_RUST_PSP_20261206.md.
#include <stddef.h>
#include <pspkernel.h>
#include <pspgu.h>

namespace psp_cache {
inline unsigned isolated_bytes(unsigned bytes) { return (bytes + 63u) & ~63u; }

template<class T> class GeReadView;
template<class T> GeReadView<T> publish(T* data, size_t count);

// A published view exposes no CPU write accessor. No alias-bit conversion is
// needed: GE addresses RAM directly after the cached producer writes back.
template<class T> class GeReadView {
    const T* data_;
    explicit GeReadView(const T* data) : data_(data) {}
    friend GeReadView<T> publish<T>(T*, size_t);
public:
    const T* data() const { return data_; }
};
template<class T> inline GeReadView<T> publish(T* data, size_t count) {
    // Precondition: count*sizeof(T) is a valid, bounded allocated range.
    sceKernelDcacheWritebackRange(data, count * sizeof(T));
    return GeReadView<T>(data);
}

// Exclusive GE writer for a cached RAM destination. The allocation must cover
// whole, isolated 64-byte cache lines; CPU access is forbidden until complete().
// Cleaning BEFORE DMA prevents a dirty CPU line from later overwriting GE data.
// Invalidating AFTER the fence also handles lines speculatively refilled by CPU.
class GeWriteDestination {
    void* data_;
    unsigned bytes_;
    GeWriteDestination(const GeWriteDestination&);
    GeWriteDestination& operator=(const GeWriteDestination&);
public:
    GeWriteDestination(void* data, unsigned isolated_size) : data_(data), bytes_(isolated_size) {
        sceKernelDcacheWritebackInvalidateRange(data_, bytes_);
    }
    void* data() const { return data_; }
    void complete() {
        if (!data_) return;
        sceGuSync(GU_SYNC_FINISH, GU_SYNC_WHAT_DONE);
        sceKernelDcacheInvalidateRange(data_, bytes_);
        data_ = NULL;
    }
};
}
#endif
