#ifndef IMEMMGR_H
#define IMEMMGR_H

#include <types.h>

typedef S32 OSHeapHandle;

extern U32 mem_base_alloc;
extern volatile OSHeapHandle the_heap;

void iMemInit();
void iMemExit();

#endif
