"""Exercise production raster opacity detection and GU blending without a PSP GPU."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class TextureAlphaTests(unittest.TestCase):
    def test_midframe_flush_preserves_rtt_target_and_draw_state(self):
        if not shutil.which("g++"):
            self.skipTest("Host G++ unavailable; run in WSL")
        source = (ROOT / "src/port/rw/rw_gu.cpp").read_text()
        routine = source[source.index("void flush_gu_midframe()"):
                         source.index("void ensure_clip_space(")]
        code = r'''
#include <stdint.h>
#include <stddef.h>
#include <assert.h>
struct RwRaster {};
struct Stats {unsigned gpu_wait_us,midframe_flushes;} s_cur_stats;
enum {GU_DIRECT,GU_SYNC_FINISH,GU_SYNC_WHAT_DONE,GU_TEXTURE_2D,GU_LIGHTING,
 GU_CULL_FACE,GU_CCW,GU_CW,GU_PSM_5650,RTT_OFFSET=0x1e0000,RTT_STRIDE=256,PSP_BUF_STRIDE=512};
enum PspModelState {PSP_MODEL_CUSTOM=0,PSP_MODEL_CAM_ORIGIN=1,PSP_MODEL_WORLD=2};
PspModelState s_model_state;
bool s_gu_list_open,s_tex_enabled,s_hw_mod_enabled,s_uv_xform_active,s_gu_tex_q16_active,s_bound_in_vram;
struct TripleBufStub { bool enabled; } s_triple_buffer = { false };
void* s_screen_draw_buffer = NULL;
struct VramCacheStub { void on_ge_sync() {} } s_vram_cache;
RwRaster* s_bound_raster;RwRaster* s_rtt_raster;
RwRaster* s_pending_rs_raster=NULL;uint32_t s_pending_rs_filter_addr=0x00001102u;bool s_rs_raster_dirty=false;
void clear_pending_rs_raster() {s_rs_raster_dirty=false;s_pending_rs_raster=NULL;s_pending_rs_filter_addr=0x00001102u;}
uint32_t s_bound_filter_addr,s_hw_mod_abgr,s_skin_vcache_frame,s_skin_cpu_vcache_frame;
void* s_skin_vcache_ptr;void* s_bound_palette;void* s_gu_list;void* s_gu_list_ptr;
uint32_t s_rtt_offset = RTT_OFFSET;
size_t s_clip_used,s_im_used;uint32_t s_im3d_idx_used;int s_cull_mode;
uintptr_t target;int target_stride;unsigned starts,uv_restores,blend_restores,fog_restores,s_depth_offset,depth_offset;
uint64_t platform_time_us() {static uint64_t t;return ++t;}
void sceGuFinish() {}
void sceGuSync(int,int) {}
// Real sceGuStart resets the buffer from GU's global screen/swap state.
void sceGuStart(int,void*) {target=0x44000;target_stride=512;depth_offset=0;++starts;}
void sceGuDepthOffset(unsigned v) {depth_offset=v;}
uint32_t s_gu_pixel_mask=0, pixel_mask_hw=0;
void sceGuPixelMask(uint32_t m) {pixel_mask_hw=m;}
void sceGuDrawBufferList(int,void* p,int stride) {target=(uintptr_t)p;target_stride=stride;}
void sceGuDisable(int) {}
void sceGuEnable(int) {}
void sceGuAmbient(unsigned) {}
void sceGuFrontFace(int) {}
void init_hw_modulate_state() {s_hw_mod_enabled=false;}
void invalidate_gu_bone_slots() {}
void reset_gu_state_cache() {}
void apply_gu_depth_state() {}
void apply_blend_state() {++blend_restores;}
void apply_fog_state() {++fog_restores;}
void bind_psp_raster(RwRaster* r,unsigned f) {s_bound_raster=r;s_bound_filter_addr=f;s_tex_enabled=true;}
void reapply_uv_xform_hw() {++uv_restores;}
'''
        code += routine
        code += r'''
int main() {
 target=17;flush_gu_midframe();assert(!starts && target==17);
 s_gu_list_open=true;s_cull_mode=0;flush_gu_midframe();
 assert(target==0x44000 && starts==1);
 RwRaster raster;s_rtt_raster=&raster;s_bound_raster=&raster;
 s_bound_filter_addr=0x3302;s_tex_enabled=true;s_cull_mode=1;
 s_hw_mod_enabled=true;s_hw_mod_abgr=0x80808080;s_uv_xform_active=true;s_gu_tex_q16_active=true;
 s_clip_used=123;s_im_used=456;s_im3d_idx_used=789;s_skin_vcache_ptr=&raster;s_depth_offset=8;
 flush_gu_midframe();assert(target==RTT_OFFSET && target_stride==256 && starts==2 && uv_restores==2 && !s_gu_tex_q16_active);
 assert(s_bound_raster==&raster && s_bound_filter_addr==0x3302 && s_tex_enabled);
 assert(s_cull_mode==1 && s_hw_mod_enabled && s_hw_mod_abgr==0x80808080);
 assert(depth_offset==8 && blend_restores==2 && fog_restores==2);
 assert(!s_clip_used && !s_im_used && !s_im3d_idx_used && !s_skin_vcache_ptr && s_skin_vcache_frame==0xffffffffu);
 s_rtt_raster=NULL;s_cull_mode=2;s_uv_xform_active=false;flush_gu_midframe();
 assert(target==0x44000 && s_cull_mode==2 && uv_restores==3 && !s_gu_tex_q16_active && s_cur_stats.midframe_flushes==3);
 // TripleBuffer active on buffer 1/2 must restore s_screen_draw_buffer instead of clobbering 0x0.
 s_triple_buffer.enabled=true;s_screen_draw_buffer=(void*)0x88000;
 s_gu_pixel_mask=0xFFFFFFFFu;pixel_mask_hw=0u;
 flush_gu_midframe();
 assert(target==0x88000 && target_stride==512 && blend_restores==4 && fog_restores==4);
 assert(s_gu_pixel_mask==0xFFFFFFFFu && pixel_mask_hw==0xFFFFFFFFu);
}
'''
        self.compile_and_run(code, "flush")

    def test_camera_texture_storage_and_reservation_are_released(self):
        if not shutil.which("g++"):
            self.skipTest("Host G++ unavailable; run in WSL")
        source = (ROOT / "src/port/rw/rw_stream.cpp").read_text()
        routines = source[source.index("RwRaster* RwRasterCreate("):
                          source.index("RwImage* RwImageSetFromRaster(")]
        code = r'''
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
typedef int RwInt32;typedef uint8_t RwUInt8;typedef int RwBool;
enum {TRUE=1,rwRASTERTYPEMASK=7,rwRASTERTYPECAMERATEXTURE=5,
 rwRASTERDONTALLOCATE=128,rwRASTERFORMAT565=512};
struct RwRaster {RwRaster* parent;int width,height,depth;uint8_t cType,cFlags,cFormat;
 int originalWidth,originalHeight;uint8_t* cpPixels;uint8_t* originalPixels;};
struct PspRasterWrap {RwRaster raster;uint32_t gu_psm,swizzled,mip_count,clut_count,pixel_bytes;
 void* owned_blob;void* vram_pixels;uint32_t vram_gen,has_alpha,clear_flags,clear_color;};
unsigned live,allocs,fail_at,reserved,allocation_size,raster_destroys;
void* RwCalloc(unsigned n,unsigned size) {if(++allocs==fail_at)return NULL;
 allocation_size=n*size;void* p=calloc(n,size);if(p)++live;return p;}
void RwFree(void* p) {if(p){assert(live);--live;free(p);}}
void psp_gu_camera_texture_reserve(int delta) {reserved+=delta;assert(reserved<2);}
void psp_gu_vram_invalidate() {}
void psp_gu_vram_release(void*) {}
void psp_gu_on_raster_destroy(RwRaster* r) {if(r)++raster_destroys;}
void sceKernelDcacheWritebackRange(void* p,unsigned) {assert(((uintptr_t)p & 63u)==0);}
'''
        code += routines
        code += r'''
int main() {
 RwRaster* r=RwRasterCreate(256,256,32,rwRASTERTYPECAMERATEXTURE);
 assert(r && !r->cpPixels && !reserved);assert(psp_rw_camera_texture_prepare(r));
 assert(r->cpPixels && r->depth==16 && r->width==256 && r->height==256);
 PspRasterWrap* w=(PspRasterWrap*)r;
 assert(live==2 && reserved==1 && w->pixel_bytes==131072 && !w->swizzled && !w->has_alpha);
 for(unsigned i=0;i<w->pixel_bytes;i++)assert(r->cpPixels[i]==0);
 assert(psp_rw_camera_texture_prepare(r) && live==2 && reserved==1);
 RwRasterDestroy(r);assert(!live && !reserved && raster_destroys==1);
 fail_at=allocs+2;r=RwRasterCreate(256,256,32,5);assert(r);
 assert(!psp_rw_camera_texture_prepare(r) && live==1 && !reserved);
 RwRasterDestroy(r);assert(!live);
 fail_at=0;
 // Shadow/z-buffer placeholders, non-power-of-two and oversized targets stay unbacked.
 const int dims[4][3]={{0,0,5},{512,512,5},{65,64,5},{256,256,5|128}};
 for(unsigned i=0;i<4;i++) {r=RwRasterCreate(dims[i][0],dims[i][1],32,dims[i][2]);
  assert(r && !psp_rw_camera_texture_prepare(r) && !r->cpPixels && !reserved);
  RwRasterDestroy(r);assert(!live);}
 r=RwRasterCreate(128,128,16,5);assert(r && psp_rw_camera_texture_prepare(r) && reserved==1);RwRasterDestroy(r);
 assert(!live && !reserved);assert(RwRasterDestroy(NULL));
 // Tiny targets still own every byte touched by 64-byte cache invalidation.
 for(int size=1;size<=8;size*=2) {
  r=RwRasterCreate(size,size,16,5);assert(r && psp_rw_camera_texture_prepare(r));
  w=(PspRasterWrap*)r;unsigned padded=(w->pixel_bytes+63u)&~63u;
  assert((uintptr_t)r->cpPixels-(uintptr_t)w->owned_blob+padded<=allocation_size);
  memset(r->cpPixels,0x77,padded);RwRasterDestroy(r);assert(!live && !reserved);
 }
}
'''
        self.compile_and_run(code, "raster")

    def compile_and_run(self, code, name):
        with tempfile.TemporaryDirectory() as tmp:
            path, exe = Path(tmp) / (name + ".cpp"), Path(tmp) / name
            path.write_text(code)
            result = subprocess.run(["g++", "-std=c++98", "-O2", "-Wall", "-Wextra", "-Werror",
                                     "-fsanitize=address,undefined", "-I", str(ROOT / "src/port/include"),
                                     str(path), "-o", str(exe)],
                                    capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            result = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)

    def test_sampled_alpha_and_vertex_alpha_both_control_blending(self):
        if not shutil.which("g++"):
            self.skipTest("Host G++ unavailable; run in WSL")
        stream = (ROOT / "src/port/rw/rw_stream.cpp").read_text()
        alpha = stream[stream.index("static bool raster_has_alpha("):
                       stream.index("RwRaster* RwRasterCreate(")]
        gu = (ROOT / "src/port/rw/rw_gu.cpp").read_text()
        blend = gu[gu.index("int rw_blend_to_gu("):gu.index("void reapply_uv_xform_hw(")]
        code = r'''
#include <stdint.h>
#include <stddef.h>
#include <assert.h>
#include <string.h>
#include "psp_blend_fix.h"
struct RwRaster {uint8_t* cpPixels;uint8_t* palette;int width,height;};
struct PspRasterWrap {RwRaster raster;uint32_t gu_psm,has_alpha,clut_count,pixel_bytes;};
enum RwBlendFunction {rwBLENDNABLEND, rwBLENDZERO, rwBLENDONE, rwBLENDSRCCOLOR,
 rwBLENDINVSRCCOLOR, rwBLENDSRCALPHA, rwBLENDINVSRCALPHA, rwBLENDDESTALPHA,
 rwBLENDINVDESTALPHA, rwBLENDDESTCOLOR, rwBLENDINVDESTCOLOR};
enum {GU_SRC_COLOR=0,GU_DST_COLOR=0,GU_ONE_MINUS_SRC_COLOR=1,GU_ONE_MINUS_DST_COLOR=1,
 GU_SRC_ALPHA=2,GU_ONE_MINUS_SRC_ALPHA=3,GU_DST_ALPHA=4,GU_ONE_MINUS_DST_ALPHA=5,
 GU_FIX=10,GU_BLEND=20,GU_ADD=0};
enum {rwRENDERSTATEVERTEXALPHAENABLE,rwRENDERSTATESRCBLEND,rwRENDERSTATEDESTBLEND};
void* s_render_states[3];RwRaster* s_bound_raster;
RwRaster* s_pending_rs_raster=NULL;bool s_rs_raster_dirty=false;
bool s_gu_blend_valid=false,s_gu_blend_enabled=false;uint32_t s_gu_blend_key=0;
bool enabled;int src,dst;unsigned sf,df;
bool gu_is_main_cam_active() {return true;}
void sceGuDisable(int) {enabled=false;}
void sceGuEnable(int) {enabled=true;}
void sceGuBlendFunc(int,int s,int d,unsigned a,unsigned b) {src=s;dst=d;sf=a;df=b;}
static bool fog_additive_seen=false;
static void sync_fog_for_blend(bool a) {fog_additive_seen=a;}
static bool dither_enabled_seen=true;
static void apply_gu_dither_state(bool e) {dither_enabled_seen=e;}
'''
        code += alpha + blend
        code += r'''
int main() {
 uint8_t pixels[16]={},palette[1024];memset(palette,255,sizeof(palette));
 PspRasterWrap rw={};rw.raster.cpPixels=pixels;rw.raster.palette=palette;
 rw.raster.width=2;rw.raster.height=2;rw.gu_psm=5;rw.clut_count=256;rw.pixel_bytes=4;
 assert(!raster_has_alpha(&rw));
 palette[7]=0; // unused transparent palette entry must not make an opaque texture blend
 assert(!raster_has_alpha(&rw));
 palette[3]=253; // PS2 CLUT alpha 127->253 is opaque, not translucent
 assert(!raster_has_alpha(&rw));
 palette[3]=255;
 pixels[3]=1;assert(raster_has_alpha(&rw));
 rw.clut_count=1;assert(!raster_has_alpha(&rw)); // OOB palette index must not read past clut_count
 rw.clut_count=256;rw.pixel_bytes=3;assert(!raster_has_alpha(&rw)); // truncated pixel buffer
 rw.pixel_bytes=2;rw.gu_psm=4;rw.clut_count=16;pixels[0]=0;pixels[1]=0x10;assert(raster_has_alpha(&rw));
 pixels[1]=0;assert(!raster_has_alpha(&rw));
 rw.gu_psm=2;rw.pixel_bytes=8;uint16_t p16[4]={0xffff,0xffff,0xffff,0xefff};
 rw.raster.cpPixels=(uint8_t*)p16;assert(raster_has_alpha(&rw));
 p16[3]=0xffff;assert(!raster_has_alpha(&rw));
 rw.gu_psm=3;rw.pixel_bytes=16;memset(pixels,255,sizeof(pixels));rw.raster.cpPixels=pixels;
 assert(!raster_has_alpha(&rw));pixels[15]=128;assert(raster_has_alpha(&rw));
 rw.pixel_bytes=12;assert(!raster_has_alpha(&rw));
 rw.gu_psm=0;assert(!raster_has_alpha(&rw));rw.raster.cpPixels=NULL;
 assert(!raster_has_alpha(&rw));
 // Opaque model pass (VERTEXALPHA=0), but a translucent glow/sky texture is bound.
 s_bound_raster=&rw.raster;rw.has_alpha=1;apply_blend_state();
 assert(enabled && src==GU_SRC_ALPHA && dst==GU_ONE_MINUS_SRC_ALPHA && dither_enabled_seen);
 rw.has_alpha=0;apply_blend_state();assert(!enabled && dither_enabled_seen);
 s_render_states[rwRENDERSTATEVERTEXALPHAENABLE]=(void*)1;
 s_bound_raster=NULL;apply_blend_state();assert(enabled && dither_enabled_seen);
 s_render_states[rwRENDERSTATESRCBLEND]=(void*)rwBLENDSRCALPHA;
 s_render_states[rwRENDERSTATEDESTBLEND]=(void*)rwBLENDONE;
 apply_blend_state();assert(enabled && src==GU_SRC_ALPHA && dst==GU_FIX && df==0xffffffffu && !dither_enabled_seen && fog_additive_seen);
 s_render_states[rwRENDERSTATESRCBLEND]=(void*)rwBLENDONE;
 s_render_states[rwRENDERSTATEDESTBLEND]=(void*)rwBLENDZERO;
 apply_blend_state();assert(sf==0xffffffffu && df==0 && dither_enabled_seen && !fog_additive_seen);
 s_render_states[rwRENDERSTATESRCBLEND]=(void*)rwBLENDINVSRCCOLOR;
 s_render_states[rwRENDERSTATEDESTBLEND]=(void*)rwBLENDDESTCOLOR;
 apply_blend_state();assert(enabled && src==GU_SRC_ALPHA && dst==GU_ONE_MINUS_SRC_ALPHA && dither_enabled_seen);
 s_render_states[rwRENDERSTATEVERTEXALPHAENABLE]=NULL;apply_blend_state();assert(!enabled && dither_enabled_seen);
}
'''
        self.compile_and_run(code, "alpha")
