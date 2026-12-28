"""Exercise real cache handoffs against separate CPU-cache and GE-RAM images."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class CacheHandoffTests(unittest.TestCase):
    def test_rtt_orders_clean_dma_fence_and_invalidate(self):
        source = (ROOT / 'src/port/rw/rw_gu.cpp').read_text()
        begin = source.index('    if (s_rtt_raster && cam == s_active_cam)',
                             source.index('RwCamera* psp_gu_camera_end_update('))
        body = source[begin:source.index('    if (!is_screen_camera(cam))', begin)]
        code = r'''
#include <assert.h>
#include <string.h>
#include <stdint.h>
#include "psp_cache_handoff.h"
static unsigned char cached[64] __attribute__((aligned(64))), ram[64];
static bool valid=true, dirty=true, pending;
static unsigned step, writebacks;
void sceKernelDcacheWritebackRange(const void* p,unsigned n) {
 assert(p==cached && n==24);memcpy(ram,cached,n);++writebacks;
}
void sceKernelDcacheWritebackInvalidateRange(const void* p,unsigned n) {
 assert(p==cached && n==64 && step++==0);
 if(dirty)memcpy(ram,cached,n);dirty=false;valid=false;
}
void sceKernelDcacheInvalidateRange(const void* p,unsigned n) {
 assert(p==cached && n==64 && step++==5 && !pending);valid=false;
}
int sceGuSync(int,int) {
 assert(step++==4 && pending);
 // A dirty CPU eviction here would destroy the GE output without prepare().
 memset(ram,0x77,64);if(dirty)memcpy(ram,cached,64);pending=false;return 0;
}
struct RwCamera {};
struct RwRaster {int width,height;unsigned char* cpPixels;};
struct PspRasterWrap : RwRaster {unsigned pixel_bytes;};
RwRaster* s_rtt_raster;RwCamera* s_active_cam;
bool s_gu_list_open,s_in_frame,s_clip_planes_valid;RwRaster* s_bound_raster;
uint32_t s_gu_pixel_mask=0;
bool s_rs_raster_dirty=false;RwRaster* s_pending_rs_raster=NULL;
void clear_pending_rs_raster(){s_rs_raster_dirty=false;s_pending_rs_raster=NULL;}
struct Engine {RwCamera* curCamera;} engine,*RwEngineInstance=&engine;
enum {GU_PSM_5650=0,RTT_OFFSET=0,RTT_STRIDE=256};
static uint32_t s_rtt_offset = RTT_OFFSET;
void* sceGeEdramGetAddr(){return ram;}
void sceGuCopyImage(int,int,int,int,int,int,void*,int,int,int,void* p) {
 assert(step++==1 && p==cached && !valid && !dirty);pending=true;
 // Simulate a speculative cached read during DMA. Post-fence invalidate is needed.
 memcpy(cached,ram,64);valid=true;
}
void sceGuTexSync(){assert(step++==2);}
void sceGuFinish(){assert(step++==3);}
RwCamera* finish(RwCamera* cam) {
'''
        code += body + 'return cam; }\n'
        code += r'''
int main() {
 // GE sees CPU-produced vertices only after publication.
 memset(cached,0x33,64);memset(ram,0,64);
 const psp_cache::GeReadView<unsigned char> view=psp_cache::publish(cached,(size_t)24);
 assert(view.data()==cached && ram[23]==0x33 && !ram[24] && writebacks==1);
 // Test the production RTT branch, including its clean/fence/reset sequence.
 memset(cached,0x55,64);dirty=true;valid=true;
 PspRasterWrap raster;raster.width=1;raster.height=1;raster.cpPixels=cached;raster.pixel_bytes=2;
 RwCamera camera;s_active_cam=&camera;s_rtt_raster=&raster;engine.curCamera=&camera;
 s_gu_list_open=s_in_frame=s_clip_planes_valid=true;s_bound_raster=&raster;
 assert(finish(&camera)==&camera && step==6 && !valid && !dirty);
 memcpy(cached,ram,64);assert(cached[0]==0x77 && cached[63]==0x77);
 assert(!s_active_cam && !s_rtt_raster && !engine.curCamera && !s_bound_raster);
 assert(!s_gu_list_open && !s_in_frame && !s_clip_planes_valid && !s_gu_pixel_mask);
}
'''
        self.compile(code, run=True)

    def test_published_view_has_no_write_access(self):
        self.compile('#include "psp_cache_handoff.h"\nvoid f() {int v=0; '
                     'psp_cache::publish(&v,(size_t)1).data()[0]=1;}\n', run=False,
                     should_compile=False)

    def compile(self, code, *, run, should_compile=True):
        if not shutil.which('g++'):
            self.skipTest('Host G++ unavailable; run in WSL')
        with tempfile.TemporaryDirectory() as tmp:
            tmp = Path(tmp)
            (tmp/'pspkernel.h').write_text('void sceKernelDcacheWritebackRange(const void*,unsigned);\n'
                'void sceKernelDcacheWritebackInvalidateRange(const void*,unsigned);\n'
                'void sceKernelDcacheInvalidateRange(const void*,unsigned);\n')
            (tmp/'pspgu.h').write_text('enum {GU_SYNC_FINISH,GU_SYNC_WHAT_DONE};\nint sceGuSync(int,int);\n')
            (tmp/'test.cpp').write_text(code)
            cmd = ['g++','-std=c++98','-O2','-Wall','-Wextra','-fsanitize=address,undefined',
                   '-I',str(tmp),'-I',str(ROOT/'src/port/include'),str(tmp/'test.cpp')]
            cmd += ['-o',str(tmp/'test')] if run else ['-c','-o',str(tmp/'test.o')]
            result = subprocess.run(cmd, capture_output=True, text=True)
            if not should_compile:
                self.assertNotEqual(result.returncode, 0)
                self.assertIn('read-only', result.stderr)
                return
            self.assertEqual(result.returncode, 0, result.stderr)
            if run:
                result = subprocess.run([str(tmp/'test')], capture_output=True, text=True)
                self.assertEqual(result.returncode, 0, result.stderr)
