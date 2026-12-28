#ifndef BFBB_PSP_DOLPHIN_OSFASTCAST_H
#define BFBB_PSP_DOLPHIN_OSFASTCAST_H

#include <dolphin/types.h>

#ifdef __cplusplus
extern "C" {
#endif

static inline void OSInitFastCast(void) {}
static inline s16 __OSf32tos16(f32 inF) { return (s16)inF; }
static inline void OSf32tos16(f32* f, s16* out) { *out = (s16)(*f); }
static inline u8 __OSf32tou8(f32 inF) { return (u8)inF; }
static inline void OSf32tou8(f32* f, u8* out) { *out = (u8)(*f); }
static inline f32 __OSs16tof32(s16 in) { return (f32)in; }
static inline void OSs16tof32(s16* in, f32* out) { *out = (f32)(*in); }
static inline f32 __OSu8tof32(u8 in) { return (f32)in; }
static inline void OSu8tof32(u8* in, f32* out) { *out = (f32)(*in); }

#ifdef __cplusplus
}
#endif

#endif
