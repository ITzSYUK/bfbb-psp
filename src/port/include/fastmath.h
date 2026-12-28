#ifndef BFBB_PSP_FASTMATH_H
#define BFBB_PSP_FASTMATH_H

#include <types.h>

#define PSVECCopy(dst, src) do { *(dst) = *(src); } while (0)
#define PSVECDotProduct(vec1, vec2) \
    return ((vec1)->x * (vec2)->x + (vec1)->y * (vec2)->y + (vec1)->z * (vec2)->z);

#endif
