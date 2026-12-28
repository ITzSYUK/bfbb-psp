// Host-only ABI fixture for unmodified PSPSDK GU emitters; not a PSP SDK replacement.
#include <stdint.h>
#include <stddef.h>
#include <assert.h>
typedef unsigned u32;
typedef unsigned short u16;
struct ScePspFMatrix4 { float v[16]; };
struct BfGuDisplayList { unsigned* start; unsigned* current; int parent_context; };
struct GuContext { BfGuDisplayList list; unsigned clear_color, clear_stencil, clear_depth; int scissor_enable, scissor_end[2]; };
struct DrawBuffer { unsigned pixel_size, width, height; };
extern "C" {
extern BfGuDisplayList* gu_list;
extern int gu_curr_context, ge_list_executed[2], gu_object_stack_depth, gu_call_mode;
extern unsigned* gu_object_stack[32];
extern GuContext gu_contexts[3];
extern DrawBuffer gu_draw_buffer;
int sceGeListUpdateStallAddr(int, void*);
int sceKernelCpuSuspendIntr();
void sceKernelCpuResumeIntr(int);
void* sceGuGetMemory(int);
void sceGuDrawArray(int,int,int,const void*,const void*);
void sceGuClear(int);
int sceGuFinishId(unsigned);
void sceGuBeginObject(int,int,const void*,const void*);
int sceGuEndObject();
void sceGuSignal(int,int);
}
enum { GU_DIRECT=0, GU_CALL=1, GU_SEND=2, GU_CALL_SIGNAL=1,
 VERTEX_TYPE=0x12, BASE=0x10, IADDR=2, VADDR=1, PRIM=4,
 FINISH=15, END=12, SIGNAL=14, RET=11, BOUNDING_BOX=7, BJUMP=9, GU_SIGNAL_PAUSE=3, BONE_MATRIX_NUMBER=0x2a,
 BONE_MATRIX_DATA=0x2b, CLEAR_MODE=0xd3, GU_SPRITES=6,
 GU_COLOR_8888=7<<2, GU_VERTEX_16BIT=2<<7, GU_TRANSFORM_2D=1<<23,
 GU_PSM_5650=0, GU_PSM_5551=1, GU_PSM_4444=2, GU_PSM_8888=3,
 GU_FAST_CLEAR_BIT=16, GU_COLOR_BUFFER_BIT=1, GU_STENCIL_BUFFER_BIT=2,
 GU_DEPTH_BUFFER_BIT=4 };
#define SCE_DISPLAY_ERROR_ARGUMENT (-1)
static inline void sendCommandi(int cmd, int arg) { *gu_list->current++=(unsigned(cmd)<<24)|(unsigned(arg)&0xffffff); }
static inline void sendCommandf(int cmd, float f) { union {float f; unsigned u;} b; b.f=f; sendCommandi(cmd,b.u>>8); }
static inline int _sceGuUpdateStallAddr() {
 return gu_curr_context==GU_DIRECT && !gu_object_stack_depth ? sceGeListUpdateStallAddr(ge_list_executed[0],gu_list->current):0;
}
