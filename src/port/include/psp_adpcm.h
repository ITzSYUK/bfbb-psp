#ifndef PSP_ADPCM_H
#define PSP_ADPCM_H
#include <stdint.h>
namespace psp_audio
{
struct Adpcm
{
    int h1, h2;
    void reset() { h1 = h2 = 0; }
#if defined(__GNUC__) && !defined(__clang__)
    __attribute__((optimize("no-tree-switch-conversion")))
#endif
    bool decode(const unsigned char frame[16], int16_t out[28])
    {
        const int filter = frame[0] >> 4;
        const int shift = frame[0] & 15;
        if (filter > 4 || shift > 12) return false;
        // Pure register/immediate lookup: zero .rodata/kuseg memory loads when executed on PSP Media Engine.
        int f0 = 0, f1 = 0;
        if (filter == 1)      { f0 = 60;  f1 = 0;   }
        else if (filter == 2) { f0 = 115; f1 = -52; }
        else if (filter == 3) { f0 = 98;  f1 = -55; }
        else if (filter == 4) { f0 = 122; f1 = -60; }
        int s1 = h1, s2 = h2;
        const unsigned char* src = frame + 2;
        int16_t* dst = out;
        for (int i = 0; i < 14; ++i)
        {
            const unsigned char byte = src[i];
            const int n0 = (int)(int8_t)((byte & 15u) << 4) * 256;
            int s = (n0 >> shift) + ((s1 * f0 + s2 * f1 + 32) >> 6);
            if (s < -32768) s = -32768;
            else if (s > 32767) s = 32767;
            dst[0] = (int16_t)s;
            s2 = s1; s1 = s;

            const int n1 = (int)(int8_t)(byte & 0xF0u) * 256;
            s = (n1 >> shift) + ((s1 * f0 + s2 * f1 + 32) >> 6);
            if (s < -32768) s = -32768;
            else if (s > 32767) s = 32767;
            dst[1] = (int16_t)s;
            s2 = s1; s1 = s;
            dst += 2;
        }
        h1 = s1; h2 = s2;
        return true;
    }
};
}
#endif
