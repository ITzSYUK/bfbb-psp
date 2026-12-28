"""Exact static draw equivalence, 16-bit boundaries and production buffer validation."""
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile
import unittest

from tools import ps2_geometry as geom

ROOT = Path(__file__).resolve().parents[1]


def build(points, triangles, *, indexed=True, uvs=None, colors=None, normals=None):
    n = len(points)
    return geom._build_psp_gu_geom_chunk(points, uvs or [(0., 0.)]*n,
        colors or [(255, 255, 255, 255)]*n, normals or [(0., 1., 0.)]*n,
        triangles, geom.RW_DEFAULT_VERSION, indexed=indexed)[12:]


def expand(blob):
    result = []
    _, version, meshes, stride = struct.unpack_from('<4s3I', blob)
    for m in range(meshes):
        mat, count, off, unique = struct.unpack_from('<4I', blob, 16+16*m)
        indices = struct.unpack_from(f'<{count}H', blob, (off+unique*stride+15)&~15) if unique else range(count)
        result.append((mat, [blob[off+i*stride:off+(i+1)*stride] for i in indices]))
    return result


class IndexedStaticTests(unittest.TestCase):
    def test_exact_packed_attributes_order_materials_and_determinism(self):
        points = [(0., 0., 1.), (1., 0., 2.), (0., 1., 3.), (0., 0., 1.)]
        draws = [(4, [(0, 1, 2), (3, 2, 1)]*8), (2, [(2, 0, 1)]*4)]
        args = dict(uvs=[(0., 0.), (1., 0.), (0., 1.), (0.25, 0.)],
                    colors=[(10, 20, 30, 40)]*4, normals=[(1., 0., 0.)]*4)
        old = build(points, draws, indexed=False, **args)
        new = build(points, draws, **args)
        self.assertEqual(expand(new), expand(old))
        self.assertEqual(new, build(points, draws, **args))
        self.assertEqual(struct.unpack_from('<I', new, 28)[0], 4)  # UV seam survives
        self.assertLess(len(new), len(old))
        # Same position+UV with distinct prelight or normals also stays distinct.
        for attr, values in [('colors', [(1, 2, 3, 4)]*3+[(1, 2, 3, 5)]),
                             ('normals', [(1., 0., 0.)]*3+[(0., 1., 0.)])]:
            kw = {attr: values}
            new = build(points, draws, **kw)
            self.assertEqual(struct.unpack_from('<I', new, 28)[0], 4)
            self.assertEqual(expand(new), expand(build(points, draws, indexed=False, **kw)))

    def test_no_savings_and_more_than_16_bit_vertices_fall_back_per_mesh(self):
        points = [(float(i), 0., 1.) for i in range(65538)]
        for count in (3, 65538):
            draws = [(0, [tuple(range(i, i+3)) for i in range(0, count, 3)])]
            new = build(points, draws)
            self.assertEqual(struct.unpack_from('<I', new, 28)[0], 0)
            self.assertEqual(expand(new), expand(build(points, draws, indexed=False)))

    def test_index_65535_is_valid(self):
        points = [(float(i), 0., 1.) for i in range(65536)]
        tris = [tuple(range(i, i+3)) for i in range(0, 65535, 3)]+[(65535, 0, 1)]
        draws = [(0, tris*2)]
        new = build(points, draws)
        self.assertEqual(struct.unpack_from('<I', new, 28)[0], 65536)
        self.assertEqual(expand(new), expand(build(points, draws, indexed=False)))

    def test_production_validation_views_ge_submission_and_six_plane_clip(self):
        if not shutil.which('g++'):
            self.skipTest('Host G++ unavailable; run in WSL')
        points = [(-12., 0., 2.), (1., 0., -1.), (0., 1., 3.),
                  (10., 8., 2.), (0., -10., 2.), (0., 0., 20.)]
        draws = [(0, [(0, 1, 2), (2, 3, 4), (2, 4, 5)]*10000)]
        old, new = build(points, draws, indexed=False), build(points, draws)
        source = (ROOT/'src/port/rw/rw_gu.cpp').read_text()
        draw = source[source.index('__attribute__((noinline))\nstatic void draw_static_elements('):source.index('__attribute__((noinline))\nstatic void flush_static_hw_run(')]
        code = r'''
#include "psp_static_geometry.h"
#include "psp_ordered_strip.h"
#include "view_clip.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vector>
enum {GU_TRIANGLES=1, GU_TEXTURE_32BITF=2, GU_COLOR_8888=4, GU_NORMAL_8BIT=8,
      GU_VERTEX_32BITF=16, GU_TRANSFORM_3D=32, GU_INDEX_16BIT=64, GU_TRIANGLE_STRIP=128,
      GU_TEXTURE_16BIT=256, GU_VERTEX_16BIT=512};
uint64_t s_strip_list_refs=0,s_strip_refs=0,s_strip_draws=0;
uint64_t s_world_list_refs=0,s_world_actual_refs=0;bool s_static_world_scope=true;
struct Stats {unsigned draws,submitted_tris,static_fast_tris,static_submit_calls,static_submit_us;} s_cur_stats;
struct PspDualPassRecorder { void record(uint32_t, uint32_t, uint8_t) {} };
static PspDualPassRecorder* s_dual_pass_rec = NULL;
bool s_render_profile=false; unsigned s_total_frames=0;
uint64_t platform_time_us() {return 0;}
void note_tex_draw() {}
static inline void ensure_tex_uv_f32() {}
std::vector<PspGuVertex28> submitted;
void sceGuDrawArray(int prim,int flags,int n,const void* ip,const void* vp) {
 assert(n>0 && n<=65535);
 assert(bool(flags&GU_INDEX_16BIT)==bool(ip));
 PspStaticVertices v((const PspGuVertex28*)vp,(const uint16_t*)ip);
 if(prim==GU_TRIANGLES) {
  assert(n%3==0); for(int i=0;i<n;++i) submitted.push_back(v[i]);
 } else {
  assert(prim==GU_TRIANGLE_STRIP && ip);
  const uint16_t* idx=(const uint16_t*)ip;
  for(int i=2;i<n;i++) {
   int a=i-2,b=i-1;if(i&1){int t=a;a=b;b=t;}
   if(idx[a]==idx[b] || idx[b]==idx[i] || idx[i]==idx[a])continue;
   submitted.push_back(v[a]);submitted.push_back(v[b]);submitted.push_back(v[i]);
  }
 }
}
'''+draw+r'''
static void* read(const char* path,unsigned& size) {
 FILE* f=fopen(path,"rb");assert(f);fseek(f,0,SEEK_END);size=ftell(f);rewind(f);
 void* p=0;assert(posix_memalign(&p,16,size)==0);assert(fread(p,1,size,f)==size);fclose(f);return p;
}
int main(int argc,char** argv) {
 assert(argc==3);unsigned as,bs;void* a=read(argv[1],as);void* b=read(argv[2],bs);
 assert(psp_gu_geometry_valid(a,as) && psp_gu_geometry_valid(b,bs));
 PspGuMeshEntry& ae=((PspGuMeshEntry*)((PspGuGeomData*)a+1))[0];
 PspGuMeshEntry& be=((PspGuMeshEntry*)((PspGuGeomData*)b+1))[0];
 PspStaticVertices av(a,ae),bv(b,be);
 assert(be.flags==6 && be.vertex_count==ae.vertex_count);
 for(unsigned i=0;i<ae.vertex_count;++i) assert(!memcmp(&av[i],&bv[i],28));
 // GE run beginning at a nonzero triangle offset, including a 16-bit count split.
 draw_static_elements(av+3,ae.vertex_count-3);
 std::vector<PspGuVertex28> expanded=submitted;submitted.clear();s_cur_stats=Stats();
 draw_static_elements(bv+3,be.vertex_count-3);
 assert(s_cur_stats.draws==2 && submitted.size()==expanded.size());
 assert(!memcmp(&submitted[0],&expanded[0],submitted.size()*28));
 // Execute production draw selection, including index base and PRIM type.
 uint16_t list[24],strip[48];uint32_t offsets[2];
 const uint16_t sequence[12]={0,1,2,2,1,3,2,3,4,4,3,5};
 memcpy(list,sequence,24);memcpy(list+12,sequence,24);
 psp_ordered_strip_mesh(list,24,strip,offsets);
 PspOrderedStripMesh mesh={offsets,strip,24};
 PspStaticVertices sv(bv.vertices,list);sv.strip=&mesh;
 submitted.clear();draw_static_elements(sv,24);
 assert(s_strip_draws==1 && s_strip_refs<s_strip_list_refs && submitted.size()==24);
 for(unsigned i=0;i<24;i++)assert(!memcmp(&submitted[i],bv.vertices+list[i],28));
 // Two PRIM draws from one large cached mesh, preserving block parity at split.
 std::vector<uint16_t> large(90000),packed(180000);std::vector<uint32_t> starts(3751);
 for(unsigned i=0;i<90000;i++)large[i]=sequence[i%12];
 psp_ordered_strip_mesh(&large[0],90000,&packed[0],&starts[0]);
 PspOrderedStripMesh big={&starts[0],&packed[0],90000};
 PspStaticVertices lv(bv.vertices,&large[0]);lv.strip=&big;
 submitted.clear();s_cur_stats=Stats();draw_static_elements(lv,90000);
 assert(s_cur_stats.draws==2 && submitted.size()==90000 && s_strip_draws==3);
 for(unsigned i=0;i<90000;i++)assert(!memcmp(&submitted[i],bv.vertices+large[i],28));
 // Exercise the real six-plane CPU clipper with both logical sequences.
 BfPlane planes[6]={{0,0,1,-0.35f},{0,0,-1,12},{1,0,1,0},{-1,0,1,0},{0,1,1,0},{0,-1,1,0}};
 BfVertex input[9],out[2][81]; BfClipStats stats[2];int count[2];
 for(int k=0;k<2;k++) {
  PspStaticVertices v=k?bv:av;
  for(int i=0;i<9;i++) {input[i].u=v[i].u;input[i].v=v[i].v;memcpy(&input[i].color,&v[i].r,4);
   input[i].x=v[i].x;input[i].y=v[i].y;input[i].z=v[i].z;}
  count[k]=bf_clip_triangles(planes,input,9,out[k],81,&stats[k]);
 }
 assert(count[0]>0 && count[0]==count[1] && stats[0].clipped>0);
 assert(!memcmp(out[0],out[1],count[0]*sizeof(BfVertex)) && !memcmp(&stats[0],&stats[1],sizeof(BfClipStats)));
 // Reject truncated/misaligned/unknown layouts and corrupt indices before DMA.
 assert(!psp_gu_geometry_valid(b,bs-1));assert(!psp_gu_geometry_valid((char*)b+1,bs-1));
 PspGuGeomData* bg=(PspGuGeomData*)b;bg->version=4;assert(!psp_gu_geometry_valid(b,bs));bg->version=2;
 uint16_t* idx=(uint16_t*)((char*)b+psp_gu_index_offset(be));idx[0]=6;
 assert(!psp_gu_geometry_valid(b,bs));idx[0]=0;
 be.vertex_offset=0xfffffff0u;assert(!psp_gu_geometry_valid(b,bs));
 be.vertex_offset=32;be.vertex_count=0xfffffffdu;assert(!psp_gu_geometry_valid(b,bs));
 free(a);free(b);
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            d = Path(tmp)
            (d/'a.bin').write_bytes(old); (d/'b.bin').write_bytes(new); (d/'test.cpp').write_text(code)
            args = ['g++','-std=c++98','-O2','-Wall','-Wextra','-Werror','-fsanitize=address,undefined',
                    '-I',str(ROOT/'src/port/include'),'-I',str(ROOT/'src/core'),str(d/'test.cpp'),
                    str(ROOT/'src/core/view_clip.c'),'-o',str(d/'test')]
            p = subprocess.run(args,capture_output=True,text=True)
            self.assertEqual(p.returncode,0,p.stderr)
            p = subprocess.run([str(d/'test'),str(d/'a.bin'),str(d/'b.bin')],capture_output=True,text=True)
            self.assertEqual(p.returncode,0,p.stderr)
