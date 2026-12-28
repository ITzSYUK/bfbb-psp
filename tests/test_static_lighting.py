"""Verify the zero-prelight rigid-prop repair using the production PSP1 routine."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class StaticLightingTests(unittest.TestCase):
    def test_black_lit_props_preserve_alpha_uv_positions_and_authored_colors(self):
        if not shutil.which("g++"):
            self.skipTest("Host G++ unavailable; run in WSL")
        source = (ROOT / "src/port/rw/rw_gu.cpp").read_text()
        vertex = ""
        routine = source[source.index("static void prepare_static_lighting("):
                         source.index("static void draw_static_psp1_atomic(")]
        code = r'''
#include <stdint.h>
#include "psp_static_geometry.h"
#include <string.h>
#include <assert.h>
typedef int RwInt32;
struct RwRGBA {uint8_t red,green,blue,alpha;};
struct RpGeometry {unsigned flags;RwRGBA* preLitLum;int numVertices;};
enum {rpGEOMETRYLIGHT=32,rpGEOMETRYPRELIT=8,rpGEOMETRYNORMALS=16};
struct PspGeometryWrap {RpGeometry geom;void* skin;PspGuGeomData* psp_gu_data;
 uint32_t psp_gu_size;uint8_t static_light_ready;};
static unsigned writes;
void sceKernelDcacheWritebackRange(void*,unsigned) {++writes;}
'''
        code += vertex + routine
        code += r'''
int main() {
 union {uint64_t align;uint8_t bytes[256];} buffer,original;
 memset(&buffer,0,sizeof(buffer));
 PspGuGeomData* gu=(PspGuGeomData*)buffer.bytes;
 gu->magic=0x31505350u;gu->version=1;gu->mesh_count=2;gu->vertex_stride=28;
 PspGuMeshEntry* e=(PspGuMeshEntry*)(gu+1);
 e[0].vertex_count=3;e[0].vertex_offset=48;
 e[1].vertex_count=3;e[1].vertex_offset=144;
 RwRGBA prelit[6];memset(prelit,0,sizeof(prelit));
 for(unsigned m=0;m<2;m++) {
  PspGuVertex28* v=(PspGuVertex28*)(buffer.bytes+e[m].vertex_offset);
  for(unsigned i=0;i<3;i++) {
   v[i].u=0.1f*i;v[i].v=0.7f;v[i].a=11+100*i;
   v[i].ny=i==0?127:i==1?-127:0;v[i].x=i*3;v[i].y=2;v[i].z=-1;
  }
 }
 memcpy(&original,&buffer,sizeof(buffer));
 PspGeometryWrap gw={};gw.geom.flags=32|8|16;gw.geom.preLitLum=prelit;gw.geom.numVertices=6;
 gw.psp_gu_data=gu;gw.psp_gu_size=sizeof(buffer);
 prepare_static_lighting(&gw);assert(writes==1 && gw.static_light_ready);
 for(unsigned m=0;m<2;m++) {
  PspGuVertex28* v=(PspGuVertex28*)(buffer.bytes+e[m].vertex_offset);
  assert(v[0].r==236 && v[1].r==148 && v[2].r==148);
  for(unsigned i=0;i<3;i++) {
   assert(v[i].r==v[i].g && v[i].r==v[i].b);
   // Compare every other byte against the original immutable vertex attributes.
   for(unsigned k=0;k<28;k++) if(k<8 || k>10)
    assert(((uint8_t*)&v[i])[k]==original.bytes[e[m].vertex_offset+i*28+k]);
  }
 }
 prepare_static_lighting(&gw);assert(writes==1);
 // Never repair unlit, skinned, absent-prelight, or authored nonzero colors.
 for(unsigned mode=0;mode<4;mode++) {
  memcpy(&buffer,&original,sizeof(buffer));gw.static_light_ready=0;
  gw.geom.flags=32|8|16;gw.geom.preLitLum=prelit;gw.skin=0;
  if(mode==0)gw.geom.flags&=~32u;
  if(mode==1)gw.skin=(void*)1;
  if(mode==2)gw.geom.preLitLum=0;
  if(mode==3)prelit[5].red=1;
  prepare_static_lighting(&gw);assert(writes==1);
  assert(memcmp(&buffer,&original,sizeof(buffer))==0);prelit[5].red=0;
 }
 // iModelRender clears PRELIT temporarily for an active light kit; the missing
 // light still has to be added to the PSP1 colors, as on the bus-stop pole.
 memcpy(&buffer,&original,sizeof(buffer));gw.static_light_ready=0;
 gw.geom.flags=32|16;gw.geom.preLitLum=prelit;
 prepare_static_lighting(&gw);assert(writes==2);
 assert(((PspGuVertex28*)(buffer.bytes+48))[0].r==236);
 // Validate all mesh extents before changing any vertex.
 memcpy(&buffer,&original,sizeof(buffer));gw.static_light_ready=0;
 gw.geom.flags=32|8|16;gw.skin=0;e[1].vertex_count=0xffffffffu;
 original=buffer;prepare_static_lighting(&gw);
 assert(writes==2 && memcmp(&buffer,&original,sizeof(buffer))==0);
 // Indexed meshes repair only unique vertices, preserving the index buffer.
 memset(&buffer,0,sizeof(buffer));gu=(PspGuGeomData*)buffer.bytes;
 gu->magic=0x31505350u;gu->version=2;gu->mesh_count=1;gu->vertex_stride=28;
 e=(PspGuMeshEntry*)(gu+1);e->vertex_count=9;e->vertex_offset=32;e->flags=1;
 PspGuVertex28* v=(PspGuVertex28*)(buffer.bytes+32);v->ny=127;v->a=77;
 gw.psp_gu_data=gu;gw.psp_gu_size=82;gw.static_light_ready=0;
 prepare_static_lighting(&gw);assert(writes==3 && v->r==236 && v->a==77);
 for(unsigned i=64;i<82;i++) assert(!buffer.bytes[i]);
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            path, exe = Path(tmp) / "lighting.cpp", Path(tmp) / "lighting"
            path.write_text(code)
            result = subprocess.run(["g++", "-std=c++98", "-O2", "-Wall", "-Wextra", "-Werror",
                                     "-fsanitize=address,undefined", "-I", str(ROOT / "src/port/include"), str(path), "-o", str(exe)],
                                    capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            result = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
