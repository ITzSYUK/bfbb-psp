#include "iTime.h"

extern "C" {
#include "platform.h"
}

#include <psptypes.h>
#include <psprtc.h>
#include <stdio.h>
#include <string.h>

static iTime s_startup_time = 0;
static F32 s_game_time = 0.0f;

static void get_local_clock(ScePspDateTime* out)
{
    memset(out, 0, sizeof(*out));
    if (sceRtcGetCurrentClockLocalTime(out) < 0)
    {
        out->year = 2026;
        out->month = 11;
        out->day = 28;
    }
}

S32 iGetMinute()
{
    ScePspDateTime t;
    get_local_clock(&t);
    return (S32)t.minute;
}

S32 iGetHour()
{
    ScePspDateTime t;
    get_local_clock(&t);
    return (S32)t.hour;
}

S32 iGetDay()
{
    ScePspDateTime t;
    get_local_clock(&t);
    return (S32)t.day;
}

S32 iGetMonth()
{
    ScePspDateTime t;
    get_local_clock(&t);
    return (S32)t.month;
}

U32 iGetCurrFormattedDate(char* input)
{
    ScePspDateTime t;
    get_local_clock(&t);
    if (!input) return 0;
    return (U32)sprintf(input, "%02u/%02u/%04u", (unsigned)t.month, (unsigned)t.day, (unsigned)t.year);
}

U32 iGetCurrFormattedTime(char* input)
{
    ScePspDateTime t;
    get_local_clock(&t);
    if (!input) return 0;
    return (U32)sprintf(input, "%02u:%02u:%02u", (unsigned)t.hour, (unsigned)t.minute, (unsigned)t.second);
}

void iTimeInit()
{
    s_startup_time = (iTime)platform_time_us();
    s_game_time = 0.0f;
}

void iTimeExit()
{
}

iTime iTimeGet()
{
    return (iTime)platform_time_us() - s_startup_time;
}

F32 iTimeDiffSec(iTime t0, iTime t1)
{
    return (F32)(t1 - t0) * 1.0e-6f;
}

F32 iTimeDiffSec(iTime time)
{
    return iTimeDiffSec(time, iTimeGet());
}

void iTimeGameAdvance(F32 elapsed)
{
    s_game_time += elapsed;
}

void iTimeSetGame(F32 time)
{
    s_game_time = time;
}

void iProfileClear(U32)
{
}

void iFuncProfileDump()
{
}

void iFuncProfileParse(char*, S32)
{
}
