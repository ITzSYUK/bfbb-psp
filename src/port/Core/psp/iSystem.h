#ifndef ISYSTEM_H
#define ISYSTEM_H

#include "rwplcore.h"
#include <types.h>
#include <stdlib.h>

#define DLFILE_BUF_SIZE 0x2800

struct dlFSUnkGlobals
{
    RwFileFunctions unk_00;
    RwFreeList* unk_2C;
};

#define GET_MAKER_CODE() (0U)
// Shared GC code converts iTime ticks with GET_BUS_FREQUENCY()/4.
// iTimeGet() uses microseconds here, independently of the physical PSP bus.
#define GET_BUS_FREQUENCY() (4000000U)

struct RwMemoryFunctions* psGetMemoryFunctions();
void iVSync();

void iSystemInit(U32 options);
void iSystemExit();

void null_func();

#endif
