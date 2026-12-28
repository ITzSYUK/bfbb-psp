// Execute production wrappers around original BSD PSPSDK emitters.
#include "guInternal.h"
#include "psp_ge_submit.h"
#include <string.h>
#include <stdio.h>
#include <stdarg.h>
extern "C" {
GuContext gu_contexts[3]; BfGuDisplayList* gu_list;
DrawBuffer gu_draw_buffer;
int gu_curr_context,ge_list_executed[2]={17,18},gu_object_stack_depth,gu_call_mode;
unsigned* gu_object_stack[32];
int __wrap_sceGuStart(int,void*);
int __wrap_sceGuFinishId(unsigned);
int __wrap_sceGeListUpdateStallAddr(int,void*);
void __wrap_sceGuClear(int);
}
static unsigned __attribute__((aligned(64))) commands[1024], ram[1024];
static unsigned updates, wb, invalidate, expected_cache;
static unsigned published_end;
extern "C" void platform_log(const char*,...) {}
extern "C" int sceKernelCpuSuspendIntr() {return 0;}
extern "C" void sceKernelCpuResumeIntr(int) {}
extern "C" void sceKernelDcacheWritebackInvalidateRange(const void* p,unsigned n) {
 assert(p==commands && n==512);invalidate++;
 // Model eviction/refill of the previous list (no unfenced reuse in this test).
 memcpy(commands,ram,n);
}
extern "C" void sceKernelDcacheWritebackRange(const void* p,unsigned n) {
 assert(((uintptr_t)p&63)==0 && n>0);
 unsigned at=(const unsigned*)p-commands;
 assert(at+n/4<=1024);
 memcpy(ram+at,p,n);wb++;
}
extern "C" int sceGeListUpdateStallAddr(int qid,void* p) {
 if(qid!=17)return 0;
 unsigned end=(unsigned*)p-commands;assert(end<=1024);
 assert(end>=published_end);
 if(expected_cache)assert(!memcmp(commands,ram,end*4));
 published_end=end;updates++;return 0;
}
extern "C" int __real_sceGuStart(int cid,void* p) {
 int parent=gu_curr_context;
 gu_curr_context=cid;gu_list=&gu_contexts[cid].list;
 gu_list->start=gu_list->current=(unsigned*)p;gu_list->parent_context=parent;
 // SDK startup writes the screen target through the uncached mirror.
 sendCommandi(0x9c,0x1234);sendCommandi(0x9d,512);
 if(cid==0){ram[0]=commands[0];ram[1]=commands[1];}
 return 0;
}
static void reset(bool batch,bool cache) {
 memset(commands,0xa5,sizeof(commands));memset(ram,0x5a,sizeof(ram));
 updates=wb=invalidate=published_end=0;expected_cache=cache;
 gu_object_stack_depth=0;
 gu_curr_context=GU_DIRECT;
 psp_ge_submit_configure(commands,sizeof(commands),batch,cache);
 assert(__wrap_sceGuStart(GU_DIRECT,commands)==0);
 assert(invalidate==unsigned(cache));
}
static void draw() {sceGuDrawArray(3,0x123456,6,(void*)0x089abc00,(void*)0x09123400);}
int main() {
 for(unsigned cache=0;cache<2;cache++)for(unsigned batch=0;batch<2;batch++) {
  reset(batch,cache);
  for(unsigned i=0;i<69;i++) {
   unsigned* start=gu_list->current;draw();
   const unsigned expect[]={0x12123456,0x10080000,0x029abc00,0x10090000,0x01123400,0x04030006};
   assert(gu_list->current==start+6 && !memcmp(start,expect,sizeof(expect)));
   unsigned expected_updates = batch ? ((i+1)<4 ? 0 : 1 + ((i+1)-4)/12) : (i+1);
   assert(updates==expected_updates);
  }
  unsigned before=updates;int size=__wrap_sceGuFinishId(0xbeef);
  assert(size==(2+69*6+2)*4 && updates==before+1);
  assert(commands[published_end-2]==0x0f00beef && commands[published_end-1]==0x0c000000);
  assert(wb==(cache?updates:0));
 }
 // List allocation cannot publish its unfilled block. Later writes must be flushed
 // even AFTER an unrelated control publication has advanced written beyond it.
 reset(true,true);
 unsigned* payload=(unsigned*)sceGuGetMemory(20);assert(updates==0);
 for(int i=0;i<5;i++)payload[i]=0x123000+i;
 assert(__wrap_sceGeListUpdateStallAddr(17,gu_list->current)==0);
 payload[0]=0xfedcba;
 draw();assert(__wrap_sceGuFinishId(0)>0);assert(ram[4]==0xfedcba);
 // SDK clear allocation, transparent clear state and last partial line.
 reset(true,true);gu_draw_buffer.pixel_size=0;gu_draw_buffer.width=480;gu_draw_buffer.height=272;
 gu_contexts[0].clear_color=0xaabbcc;gu_contexts[0].clear_depth=65535;
 __wrap_sceGuClear(GU_COLOR_BUFFER_BIT|GU_DEPTH_BUFFER_BIT);
 assert(updates==0);for(int i=0;i<3;i++)draw();assert(updates==1);
 for(int i=0;i<11;i++)draw();assert(updates==1);
 draw();assert(updates==2);
 assert(__wrap_sceGuFinishId(0)>0);assert(ram[4]==0xaabbcc);
 // restart removes dirty stale previous-frame lines before uncached SDK prologue.
 commands[1]=0xdeadbeef;published_end=0;
 assert(__wrap_sceGuStart(0,commands)==0 && invalidate==2);
 draw();assert(__wrap_sceGuFinishId(7)>0);assert(ram[1]==0x9d000200);
 // Real nested SDK object backpatches must reach RAM before publication.
 reset(true,true);sceGuBeginObject(0x123,8,0,(void*)0x089abc00);
 unsigned* patch=gu_object_stack[0];
 sceGuBeginObject(0x123,8,0,(void*)0x089abc00);
 for(int i=0;i<64;i++)draw();assert(!updates);
 assert(sceGuEndObject()==1 && !updates);
 assert(sceGuEndObject()==0 && updates==1);
 assert(patch[0]==(0x10000000|(((uintptr_t)gu_list->current>>8)&0xf0000)));
 assert(patch[1]==(0x09000000|((uintptr_t)gu_list->current&0xffffff)));
 draw();sceGuSignal(1,0xdead);assert(updates==2);
 assert(commands[published_end-2]==0x0e01dead && commands[published_end-1]==0x0c000000);
 unsigned before=updates;
 assert(__wrap_sceGeListUpdateStallAddr(17,(void*)((uintptr_t)commands+4100))<0 && updates==before);
 assert(__wrap_sceGeListUpdateStallAddr(17,(char*)commands+3)<0 && updates==before);
 gu_list->current=commands+1020;draw();assert(gu_list->current==commands+1020);
 assert(sceGuGetMemory(100)==NULL && gu_list->current==commands+1020);
 gu_list->current=commands+1023;assert(__wrap_sceGuFinishId(0)<0);
 // Unknown/non-direct lists preserve SDK behaviour and never use our cache.
 reset(true,true);unsigned other[64];__wrap_sceGuStart(GU_CALL,other);
 draw();assert(!updates && wb==0);assert(__wrap_sceGuFinishId(0)>0);
 assert(gu_curr_context==GU_DIRECT);draw();assert(__wrap_sceGuFinishId(0)>0 && updates==1 && wb==1);
 // Direct 4x3 GE matrix emitters must match PSPSDK bit layout and reject NaN/Inf/huge floats.
 reset(true,true);
 float mat[16]={
  1.0f, 0.25f, -0.5f, 999.0f,
  -0.75f, 1.5f, 0.0f, 999.0f,
  0.5f, -0.25f, 2.0f, 999.0f,
  12.5f, -3.25f, 45.0f, 1.0f
 };
 unsigned* mstart=gu_list->current;
 assert(psp_ge_emit_model_matrix(mat));
 assert(gu_list->current==mstart+13);
 assert(mstart[0]==0x3a000000u);
 {
  const int idx[12]={0,1,2,4,5,6,8,9,10,12,13,14};
  for(int k=0;k<12;k++){unsigned bits;memcpy(&bits,&mat[idx[k]],4);assert(mstart[1+k]==(0x3b000000u|(bits>>8)));}
 }
 unsigned* bstart=gu_list->current;
 assert(psp_ge_emit_bone_matrix(5,mat));
 assert(gu_list->current==bstart+13);
 assert(bstart[0]==(0x2a000000u|(5u*12u)));
 {
  const int idx[12]={0,1,2,4,5,6,8,9,10,12,13,14};
  for(int k=0;k<12;k++){unsigned bits;memcpy(&bits,&mat[idx[k]],4);assert(bstart[1+k]==(0x2b000000u|(bits>>8)));}
 }
 assert(!psp_ge_emit_bone_matrix(8,mat));
 float bad_mat[16];memcpy(bad_mat,mat,sizeof(mat));
 bad_mat[12]=1e20f;
 unsigned* cur_bad=gu_list->current;
 assert(!psp_ge_emit_model_matrix(bad_mat));
 assert(!psp_ge_emit_bone_matrix(0,bad_mat));
 assert(gu_list->current==cur_bad);
 assert(psp_ge_matrix4x3_is_finite(mat));
 assert(!psp_ge_matrix4x3_is_finite(bad_mat));
 assert(psp_ge_matrix4x3_is_finite_inline(mat));
 assert(!psp_ge_matrix4x3_is_finite_inline(bad_mat));
 unsigned* cur_b1=gu_list->current;
 assert(psp_ge_emit_bone_matrix(3,mat));
 unsigned* cur_b2=gu_list->current;
 psp_ge_emit_bone_matrix_trusted(3,mat);
 unsigned* cur_b3=gu_list->current;
 assert(cur_b2-cur_b1==13 && cur_b3-cur_b2==13);
 assert(memcmp(cur_b1,cur_b2,13*sizeof(unsigned))==0);
 {
  const uint8_t bslots[3]={1,4,7};
  const float* bmats[3]={mat,mat,mat};
  unsigned* bb0=gu_list->current;
  assert(psp_ge_emit_bone_batch_trusted(bslots,bmats,3));
  unsigned* bb1=gu_list->current;
  assert(bb1-bb0==39);
  assert(bb0[0]==(0x2a000000u|(1u*12u)));
  assert(bb0[13]==(0x2a000000u|(4u*12u)));
  assert(bb0[26]==(0x2a000000u|(7u*12u)));
  assert(memcmp(bb0+1,cur_b1+1,12*sizeof(unsigned))==0);
  assert(memcmp(bb0+14,cur_b1+1,12*sizeof(unsigned))==0);
  assert(memcmp(bb0+27,cur_b1+1,12*sizeof(unsigned))==0);
  const uint8_t bad_slot[1]={8};
  assert(!psp_ge_emit_bone_batch_trusted(bad_slot,bmats,1));
  assert(gu_list->current==bb1);
 }
 // C5: near-full check, FINISH/END reserve, and matrix emitters returning false when list is full.
 gu_list->current=commands+1024-20; // 80 bytes left (< 52 + 64)
 assert(psp_ge_submit_near_full(32));
 assert(!psp_ge_submit_near_full(8));
 assert(!psp_ge_emit_model_matrix(mat));
 assert(!psp_ge_emit_bone_matrix(0,mat));
 assert(!psp_ge_emit_bone_matrix_trusted(0,mat));
 {
  const uint8_t s1[2]={0,1}; const float* m1[2]={mat,mat};
  assert(!psp_ge_emit_bone_batch_trusted(s1,m1,2));
 }
 assert(gu_list->current==commands+1024-20);
 assert(__wrap_sceGuFinishId(0x1234)>0);
 // Configurable kick policies: finish-only, after-env manual kick, and custom batching.
 reset(true,true);
 psp_ge_submit_set_kick_policy(0xFFFFFFFFu,0xFFFFFFFFu,false);
 for(unsigned i=0;i<60;i++)draw();
 assert(updates==0);
 assert(__wrap_sceGuFinishId(1)>0 && updates==1 && wb==1);
 reset(true,true);
 psp_ge_submit_set_kick_policy(0xFFFFFFFFu,8u,true);
 for(unsigned i=0;i<20;i++)draw();
 assert(updates==0);
 psp_ge_submit_kick_now();
 assert(updates==1);
 psp_ge_submit_kick_now(); // already kicked: idempotent
 assert(updates==1);
 for(unsigned i=0;i<7;i++)draw();
 assert(updates==1);
 draw();
 assert(updates==2);
 assert(__wrap_sceGuFinishId(2)>0 && updates==3 && wb==3);
 // Batched texture bind emitter: exact opcodes matching libpspgu + single TFLUSH.
 reset(true,true);
 {
  PspGeTexBindCmd t;
  memset(&t,0,sizeof(t));
  t.set_cmode=1; t.clut_mask=0x0F;
  t.set_clut=1; t.clut_blocks=2; t.clut_ptr=(const void*)0x09123400u;
  t.set_mode=1; t.psm=4; t.max_mip=2; t.swizzled=1;
  t.set_images=1; t.width=128; t.height=64;
  t.level0_ptr=(const void*)0x04248000u;
  t.mip_base_ptr=NULL; // contiguous T4 mip chain in VRAM
  t.set_filter=1; t.filter_min=6; t.filter_mag=1;
  t.set_wrap=1; t.wrap_u=0; t.wrap_v=1;
  unsigned* tb0=gu_list->current;
  assert(psp_ge_emit_tex_bind(t));
  unsigned* tb1=gu_list->current;
  assert(tb1-tb0==18); // 1 cmode + 3 clut + 2 mode + 9 images + 1 flush + 1 filter + 1 wrap
  assert(tb0[0]==0xC5000F03u);
  assert(tb0[1]==0xB0123400u);
  assert(tb0[2]==0xB1090000u);
  assert(tb0[3]==0xC4000002u);
  assert(tb0[4]==0xC2020001u);
  assert(tb0[5]==0xC3000004u);
  // Level 0: 128x64 @ 0x04248000 (size 4096B for T4)
  assert(tb0[6]==0xA0248000u);
  assert(tb0[7]==0xA8040080u);
  assert(tb0[8]==0xB8000607u);
  // Level 1: 64x32 @ 0x04249000 (size 1024B for T4)
  assert(tb0[9]==0xA1249000u);
  assert(tb0[10]==0xA9040040u);
  assert(tb0[11]==0xB9000506u);
  // Level 2: 32x16 @ 0x04249400
  assert(tb0[12]==0xA2249400u);
  assert(tb0[13]==0xAA040020u);
  assert(tb0[14]==0xBA000405u);
  // Exactly ONE TFLUSH!
  assert(tb0[15]==0xCB000000u);
  assert(tb0[16]==0xC6000106u);
  assert(tb0[17]==0xC7000100u);
  // Separate mip_base_ptr (T8 fallback: 64x64 => 4096B stride)
  PspGeTexBindCmd t2;
  memset(&t2,0,sizeof(t2));
  t2.set_images=1; t2.psm=5; t2.max_mip=1; t2.width=64; t2.height=64;
  t2.level0_ptr=(const void*)0x04250000u;
  t2.mip_base_ptr=(const void*)0x08900000u;
  unsigned* t20=gu_list->current;
  assert(psp_ge_emit_tex_bind(t2));
  assert(gu_list->current-t20==7); // 6 images + 1 flush
  assert(t20[0]==0xA0250000u);
  assert(t20[3]==0xA1901000u);
  assert(t20[4]==0xA9080020u);
  assert(t20[5]==0xB9000505u);
  assert(t20[6]==0xCB000000u);
  // Overflow safety: no partial words emitted when room() fails.
  gu_list->current=commands+1024-20; // 80 bytes left (< 72 + 64)
  assert(!psp_ge_emit_tex_bind(t));
  assert(gu_list->current==commands+1024-20);
  // Empty command is a no-op returning true.
  PspGeTexBindCmd empty; memset(&empty,0,sizeof(empty));
  assert(psp_ge_emit_tex_bind(empty));
  assert(gu_list->current==commands+1024-20);
 }
 // Zero-struct fast texture emitters must produce identical words to psp_ge_emit_tex_bind.
 reset(true,true);
 {
  unsigned* f0=gu_list->current;
  assert(psp_ge_emit_clut_fast(true,0x0F,2,(const void*)0x09123400u));
  assert(psp_ge_emit_tex_images_fast(true,4,2,1,128,64,(const void*)0x04248000u,NULL));
  assert(psp_ge_emit_tex_filter_wrap_fast(true,6,1,true,0,1));
  unsigned* f1=gu_list->current;
  assert(f1-f0==18);
  assert(f0[0]==0xC5000F03u);
  assert(f0[1]==0xB0123400u);
  assert(f0[2]==0xB1090000u);
  assert(f0[3]==0xC4000002u);
  assert(f0[4]==0xC2020001u);
  assert(f0[5]==0xC3000004u);
  assert(f0[6]==0xA0248000u);
  assert(f0[15]==0xCB000000u);
  assert(f0[16]==0xC6000106u);
  assert(f0[17]==0xC7000100u);
  gu_list->current=commands+1024-20;
  assert(!psp_ge_emit_tex_images_fast(true,4,2,1,128,64,(const void*)0x04248000u,NULL));
  assert(gu_list->current==commands+1024-20);
 }
 // Direct 3-word GE fog emitter: exact match with libpspgu sceGuFog (FCOL/FFAR/FDIST).
 reset(true,true);
 {
  unsigned* fg0=gu_list->current;
  const float near_f=30.0f, far_f=57.6f;
  const float dist_f=1.0f/(far_f-near_f);
  uint32_t fb=0, db=0;
  memcpy(&fb,&far_f,4); memcpy(&db,&dist_f,4);
  assert(psp_ge_emit_fog_fast(near_f,far_f,0xFF123456u));
  assert(gu_list->current-fg0==3);
  assert(fg0[0]==0xCF123456u);
  assert(fg0[1]==(0xCD000000u|(fb>>8)));
  assert(fg0[2]==(0xCE000000u|(db>>8)));
  // Equal near/far emits dist=0.0f without NaN/Inf.
  unsigned* fg1=gu_list->current;
  assert(psp_ge_emit_fog_fast(40.0f,40.0f,0x00ABCDEFu));
  assert(gu_list->current-fg1==3);
  assert(fg1[0]==0xCFABCDEFu && fg1[2]==0xCE000000u);
  // Overflow safety: no partial words emitted when room() fails.
  gu_list->current=commands+1024-18; // 72 bytes left (< 12 + 64)
  assert(!psp_ge_emit_fog_fast(30.0f,57.6f,0u));
  assert(gu_list->current==commands+1024-18);
 }
 assert(__wrap_sceGuFinishId(3)>0);
 puts("GE emit/publish/cache invariants OK");
}
