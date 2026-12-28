"""Exercise the production AABB builder/classifiers and allocation failure paths."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

from tools import ps2_geometry

ROOT = Path(__file__).resolve().parents[1]


class StaticMeshCullingTests(unittest.TestCase):
    def test_scene_groups_preserve_atom_order_and_frustum_classification(self):
        if not shutil.which('g++'):
            self.skipTest('Host G++ unavailable; run in WSL')
        env = (ROOT / 'src/port/Core/psp/iEnv.cpp').read_text()
        gu = (ROOT / 'src/port/rw/rw_gu.cpp').read_text()
        structs = env[env.index('struct PspEnvRenderItem'):env.index('static PspEnvRenderPlan s_env_plans')]
        groups = env[env.index('#pragma GCC push_options'):env.index('static void build_env_plan')]
        groups += '\n#pragma GCC pop_options\n'
        classify = gu[gu.index('static const int kFrustumTestOrder'):gu.index('extern "C" void psp_port_count_early_prop_lod')]
        code = r'''
#include "psp_draw_distance.h"
#include "psp_prop_lod.h"
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
typedef uint16_t U16;
typedef uint32_t U32;
struct iEnv;
struct xJSPHeader;
struct RpAtomic { unsigned order; };
struct RwMatrix;
struct RwV3d { float x, y, z; };
struct RwSphere { RwV3d center; float radius; };
struct RwPlane { RwV3d normal; float distance; };
struct RwFrustumPlane { RwPlane plane; };
struct RwCamera { RwFrustumPlane frustumPlanes[6]; };
enum RwFrustumTestResult { rwSPHEREOUTSIDE, rwSPHEREBOUNDARY, rwSPHEREINSIDE };
static const RwCamera* s_active_cam;
static RwV3d s_cam_pos = { 0, 0, 0 };
static PspDrawDistance s_draw_distance = {};
static struct { U32 env_group_tests, env_group_culled_atomics, env_group_inside_atomics; } s_cur_stats;
static const U16 NO_GROUP = 0xFFFF;
static const U32 JSP_GROUP_SIZE = 8;
static bool s_group_cull_enabled = true;
static void* RwMalloc(size_t n) { return malloc(n); }
static void* RwCalloc(size_t n, size_t size) { return calloc(n, size); }
static void RwFree(void* p) { free(p); }
''' + structs + groups + classify + r'''
int main()
{
    RpAtomic atomics[131] = {};
    PspEnvRenderItem items[131] = {};
    PspEnvRenderPlan plan = {};
    plan.items = items;
    plan.count = 131;
    for (U32 i = 0; i < plan.count; ++i)
    {
        atomics[i].order = i;
        items[i].atomic = &atomics[i];
        items[i].is_identity = true;
        items[i].is_default_cb = i != 3;
        items[i].group = NO_GROUP;
        items[i].worldSphere.center.x = (i % 2 ? 80.0f : -80.0f) + float(i % 11);
        items[i].worldSphere.center.y = float(i % 5);
        items[i].worldSphere.center.z = float(i % 9);
        items[i].worldSphere.radius = i != 12 ? 2.0f : 0.0f;
    }
    build_env_groups(plan);
    assert(plan.group_count == (plan.count - 2 + JSP_GROUP_SIZE - 1) / JSP_GROUP_SIZE);
    assert(items[3].group == NO_GROUP && items[12].group == NO_GROUP);
    for (U32 i = 0; i < plan.count; ++i)
    {
        assert(items[i].atomic->order == i);
        if (items[i].group == NO_GROUP) continue;
        const RwSphere& group = plan.groups[items[i].group].bound;
        const RwSphere& member = items[i].worldSphere;
        const float dx = group.center.x - member.center.x;
        const float dy = group.center.y - member.center.y;
        const float dz = group.center.z - member.center.z;
        assert(sqrtf(dx * dx + dy * dy + dz * dz) + member.radius < group.radius);
    }
    RwCamera camera = {};
    s_active_cam = &camera;
    for (unsigned offset = 0; offset < 6; ++offset)
    {
        for (int pos = -160; pos <= 160; ++pos)
        {
            for (unsigned i = 0; i < 6; ++i) camera.frustumPlanes[i].plane.distance = 1000.0f;
            RwPlane& p = camera.frustumPlanes[offset].plane;
            p.normal.x = -1.0f;
            p.distance = float(pos);
            for (U32 j = 0; j < plan.group_count; ++j)
                plan.groups[j].visibility = psp_gu_env_group_visibility(&camera, plan.groups[j].bound,
                                                                        plan.groups[j].count);
            for (U32 i = 0; i < plan.count; ++i)
            {
                if (items[i].group == NO_GROUP) continue;
                const RwSphere& sphere = items[i].worldSphere;
                const float distance = -sphere.center.x - p.distance;
                const RwFrustumTestResult vis = plan.groups[items[i].group].visibility;
                if (vis == rwSPHEREOUTSIDE) assert(distance > sphere.radius);
                if (vis == rwSPHEREINSIDE) assert(distance <= -sphere.radius);
            }
        }
    }
    assert(s_cur_stats.env_group_culled_atomics && s_cur_stats.env_group_inside_atomics);
    // Radial draw-distance culling also rejects wide-FOV corner JSP groups outside 1.15*far_z.
    for (unsigned i = 0; i < 6; ++i)
    {
        camera.frustumPlanes[i].plane.normal.x = 0.0f;
        camera.frustumPlanes[i].plane.normal.y = 0.0f;
        camera.frustumPlanes[i].plane.normal.z = 0.0f;
        camera.frustumPlanes[i].plane.distance = 1000.0f;
    }
    s_draw_distance.configured = 80.0f;
    assert(s_draw_distance.begin(400.0f, true, true, false));
    RwSphere grp_corner_out = { { 70.0f, 0.0f, 70.0f }, 2.0f };
    RwSphere grp_corner_edge = { { 59.5f, 0.0f, 59.5f }, 2.0f };
    RwSphere grp_corner_in = { { 40.0f, 0.0f, 50.0f }, 2.0f };
    assert(psp_gu_env_group_visibility(&camera, grp_corner_out, 4) == rwSPHEREOUTSIDE);
    assert(psp_gu_env_group_visibility(&camera, grp_corner_edge, 4) == rwSPHEREBOUNDARY);
    assert(psp_gu_env_group_visibility(&camera, grp_corner_in, 4) == rwSPHEREINSIDE);
    s_draw_distance.end();
    RwFree(plan.groups);

    assert(psp_prop_use_early_lod(38 * 38, 50 * 50, 1, false));
    assert(!psp_prop_use_early_lod(34 * 34, 50 * 50, 1, false));
    assert(psp_prop_use_early_lod(34 * 34, 50 * 50, 1, true));
    assert(psp_prop_use_early_lod(38 * 38, 50 * 50, 6, true));
    assert(!psp_prop_use_early_lod(38 * 38, 50 * 50, 10, true));
    assert(!psp_prop_use_early_lod(13 * 13, 25 * 25, 1, true));

    // Screen-space culling (7.5px hide / 9.5px show, z > 24 + r):
    // r=0.8m at z=60m is ~6.4px diameter -> hidden; r=1.1m at z=60m is ~8.8px -> visible (stays hidden on exit).
    assert(psp_prop_subpixel(0, 0, 60, .8f, 1, .6f, false));
    assert(!psp_prop_subpixel(40, 0, 60, .8f, 1, .6f, false));
    assert(!psp_prop_subpixel(0, 0, 60, 1.1f, 1, .6f, false));
    assert(psp_prop_subpixel(0, 0, 60, 1.1f, 1, .6f, true));
    assert(!psp_prop_subpixel(0, 0, 20, .01f, 1, .6f, true));

    // Scaled noRenderDist: 75% for small/medium props (<=100m, r<=2m), floored at 26m; landmarks untouched.
    assert(fabsf(psp_prop_scaled_norender_dist(60.0f * 60.0f, 1.0f) - 45.0f * 45.0f) < 1e-2f);
    assert(fabsf(psp_prop_scaled_norender_dist(30.0f * 30.0f, 0.5f) - 26.0f * 26.0f) < 1e-2f);
    assert(psp_prop_scaled_norender_dist(200.0f * 200.0f, 1.0f) == 0.0f);
    assert(psp_prop_scaled_norender_dist(60.0f * 60.0f, 3.0f) == 0.0f);

    // Default smooth fade-out for decorative rigid props lacking authored noRenderDist (1e38f):
    assert(fabsf(psp_prop_default_norender_dist(1e38f, 0.5f, true) - 38.0f * 38.0f) < 1e-2f);
    assert(fabsf(psp_prop_default_norender_dist(1e38f, 1.0f, true) - 54.0f * 54.0f) < 1e-2f);
    assert(fabsf(psp_prop_default_norender_dist(1e38f, 1.8f, false) - 66.0f * 66.0f) < 1e-2f);
    assert(psp_prop_default_norender_dist(1e38f, 1.8f, true) == 0.0f);
    assert(psp_prop_default_norender_dist(1e38f, 3.0f, false) == 0.0f);
    assert(psp_prop_default_norender_dist(60.0f * 60.0f, 0.5f, false) == 0.0f);

    // Distant tiki smooth fade (50-58m) and full render/skin/shadow skip past 58m:
    float tiki_a = 0.0f;
    assert(psp_tiki_far_alpha(40.0f * 40.0f, &tiki_a) && tiki_a == 1.0f);
    assert(psp_tiki_far_alpha(54.0f * 54.0f, &tiki_a) && fabsf(tiki_a - 0.5f) < 1e-3f);
    assert(!psp_tiki_far_alpha(58.0f * 58.0f, &tiki_a) && tiki_a == 0.0f);
    assert(!psp_tiki_far_alpha(70.0f * 70.0f, &tiki_a) && tiki_a == 0.0f);

    // Pickup distance culling: shinies 28m, underwear 32m (24m full HP), sock 35m, spatula 45m; flying exempt.
    assert(psp_pickup_cull(30, 0, 0, 0, 0, 0, 0, false));
    assert(!psp_pickup_cull(25, 0, 0, 0, 0, 0, 0, false));
    assert(psp_pickup_cull(26, 0, 0, 1, 1, 0, 0, true));
    assert(!psp_pickup_cull(26, 0, 0, 1, 1, 0, 0, false));
    assert(psp_pickup_cull(34, 0, 0, 1, 1, 0, 0, false));
    assert(psp_pickup_cull(36, 0, 0, 1, 6, 0, 0, false));
    assert(!psp_pickup_cull(40, 0, 0, 1, 0, 0, 0, false));
    assert(psp_pickup_cull(48, 0, 0, 1, 0, 0, 0, false));
    assert(!psp_pickup_cull(100, 0, 0, 0, 0, 0x4, 0, false));
    assert(!psp_pickup_cull(100, 0, 0, 0, 0, 0, 1, false));
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / 'scene_groups'
            result = subprocess.run(
                ['g++', '-std=c++98', '-O2', '-Wall', '-Wextra', '-Werror',
                 '-fsanitize=address,undefined', '-fno-pie', '-no-pie',
                 '-I', str(ROOT / 'src/port/include'), '-x', 'c++', '-', '-o', str(exe)],
                input=code, capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            result = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)

    def test_production_hierarchy_preserves_culling_and_releases_failed_builds(self):
        if not shutil.which('g++'):
            self.skipTest('Host G++ unavailable; run in WSL')
        source = (ROOT/'src/port/rw/rw_gu.cpp').read_text()
        internal = (ROOT/'src/port/rw/rw_psp_internal.h').read_text()
        stream = (ROOT/'src/port/rw/rw_stream.cpp').read_text()
        structs = internal[internal.index('struct PspMeshChunkBounds'):internal.index('// Wrapped RpGeometry')]
        plane_start = source.index('struct PspFastPlane')
        plane = source[plane_start:source.index('};', plane_start)+2]
        builder = source[source.index('void build_psp_gu_chunks('):source.index('inline void transform_planes_to_local(')]
        classifiers = source[source.index('inline void transform_planes_to_local('):source.index('inline uint8_t guard_side_outcode_planes(')]
        release = stream[stream.index('    if (gw->psp_gu_chunks)'):stream.index('    if (gw->psp_gu_data) RwFree')]
        # Distinct material meshes: near crossing, far/off-screen, wholly inside,
        # thin bounds at a large coordinate, and an empty mesh. Uneven final chunks.
        points, draws = [], []
        for material, center in enumerate(((0., 0., .3), (120., 0., 8.), (0., 0., 20.),
                                           (10000., -1000., 300.), (0., 0., -10.))):
            triangles = []
            for i in range(137):
                x, y, z = center
                x += (i % 13)*.11; y += (i % 7)*.09; z += (i % 11)*.03
                j = len(points)
                points.extend(((x, y, z), (x+.1, y, z+.1), (x, y+.1, z-.1)))
                triangles.extend([(j, j+1, j+2)]*2)
            draws.append((material, triangles))
        draws.append((5, []))
        # A single child and a single superchunk reuse the material test in the
        # renderer; cover both, including exact 8/64-triangle boundaries.
        for count in (1, 8, 9, 63, 64, 65):
            draws.append((len(draws), [(0, 1, 2)]*count))
        code = r'''
#include "psp_static_geometry.h"
#include <assert.h>
#include <stdint.h>
#include <float.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <set>
#include <vector>
enum {PSP_CHUNK_VERTS=24, PSP_SUPER_CHUNKS=8};
struct V3 {float x,y,z;};
struct RwMatrix {V3 right,up,at,pos;};
'''+structs+plane+r'''
struct PspGeometryWrap {PspGuGeomData* psp_gu_data; PspMeshChunkTable* psp_gu_chunks; int chunk_cache_ready; float world_anchor[3]; uint8_t has_world_anchor;};
static std::set<void*> live;
static unsigned allocation,fail_at;
void* RwMalloc(size_t n) {
 if (++allocation==fail_at) return NULL;
 void* p=malloc(n);assert(p);assert(live.insert(p).second);return p;
}
void* RwCalloc(size_t n,size_t size) {void* p=RwMalloc(n*size);if(p)memset(p,0,n*size);return p;}
void RwFree(void* p) {assert(live.erase(p)==1);free(p);}
'''+builder+classifiers+r'''
void release(PspGeometryWrap* gw) {
'''+release+r'''
 gw->psp_gu_chunks=NULL;
}
unsigned rng=1701;
float randomf(float lo,float hi) {rng=rng*1664525u+1013904223u;return lo+(hi-lo)*float(rng>>8)/16777216.0f;}
void make_planes(PspFastPlane* out,float tangent) {
 const float raw[6][4]={{0,0,1,-.35f},{0,0,-1,500},{1,0,tangent,0},
                      {-1,0,tangent,0},{0,1,tangent*.6f,0},{0,-1,tangent*.6f,0}};
 for(int i=0;i<6;i++) {PspFastPlane& p=out[i];p.x=raw[i][0];p.y=raw[i][1];p.z=raw[i][2];p.d=raw[i][3];
  p.ax=fabsf(p.x);p.ay=fabsf(p.y);p.az=fabsf(p.z);}
}
void verify(const PspFastPlane* clip,const PspFastPlane* guard,const PspMeshChunkBounds& b,
            unsigned parent_c,unsigned parent_g) {
 unsigned ac=0,ag=0,bc=0,bg=0;
 int a=classify_chunk_fast(clip,guard,b.cx,b.cy,b.cz,b.ex,b.ey,b.ez,ac,ag);
 int k=classify_chunk_masked(clip,guard,b.cx,b.cy,b.cz,b.ex,b.ey,b.ez,parent_c,parent_g,bc,bg);
 assert(a==k);if(a>=0)assert(ac==bc && ag==bg);
}
void check_meshes(const PspGeometryWrap& gw,const PspFastPlane* clip,const PspFastPlane* guard) {
 const PspMeshChunkTable& t=*gw.psp_gu_chunks;
 const PspGuMeshEntry* e=(const PspGuMeshEntry*)(gw.psp_gu_data+1);
 for(unsigned m=0;m<t.mesh_count;m++) {
  if(!t.mesh_chunk_count[m])continue;
  const PspMeshChunkBounds& b=t.meshes[m];unsigned mc=0,mg=0;
  int cls=classify_chunk_fast(clip,guard,b.cx,b.cy,b.cz,b.ex,b.ey,b.ez,mc,mg);
  for(unsigned s=0;s<t.mesh_super_count[m];s++) {
   const PspMeshChunkBounds& sb=t.supers[t.mesh_super_offset[m]+s];
   assert(b.cx-b.ex<=sb.cx-sb.ex && b.cx+b.ex>=sb.cx+sb.ex);
   assert(b.cy-b.ey<=sb.cy-sb.ey && b.cy+b.ey>=sb.cy+sb.ey);
   assert(b.cz-b.ez<=sb.cz-sb.ez && b.cz+b.ez>=sb.cz+sb.ez);
   unsigned sc=0,sg=0;int old=classify_chunk_fast(clip,guard,sb.cx,sb.cy,sb.cz,sb.ex,sb.ey,sb.ez,sc,sg);
   if(cls<0)assert(old<0);else verify(clip,guard,sb,mc,mg);
   if(cls>=0 && mc==0)assert(old==1);
  }
  // Bounds also contain every actual indexed/expanded vertex.
  PspStaticVertices v(gw.psp_gu_data,e[m]);
  for(unsigned i=0;i<e[m].vertex_count;i++) {
   assert(v[i].x>=b.cx-b.ex && v[i].x<=b.cx+b.ex);
   assert(v[i].y>=b.cy-b.ey && v[i].y<=b.cy+b.ey);
   assert(v[i].z>=b.cz-b.ez && v[i].z<=b.cz+b.ez);
  }
 }
}
int main(int argc,char** argv) {
 assert(argc==3);PspFastPlane clip[6],guard[6];make_planes(clip,1);make_planes(guard,7);
 for(int f=1;f<argc;f++) {
  FILE* in=fopen(argv[f],"rb");assert(in);fseek(in,0,SEEK_END);size_t n=ftell(in);rewind(in);
  void* data=NULL;assert(!posix_memalign(&data,16,n));assert(fread(data,1,n,in)==n);fclose(in);
  assert(psp_gu_geometry_valid(data,n));std::vector<unsigned char> original((unsigned char*)data,(unsigned char*)data+n);
  // Every one of the eight owned allocations can fail without a leak or partial table.
  for(unsigned failure=1;failure<=8;failure++) {
   allocation=0;fail_at=failure;PspGeometryWrap gw={(PspGuGeomData*)data,NULL,0,{0,0,0},0};
   build_psp_gu_chunks(&gw);assert(gw.chunk_cache_ready && !gw.psp_gu_chunks && live.empty());
  }
  allocation=0;fail_at=0;PspGeometryWrap gw={(PspGuGeomData*)data,NULL,0,{0,0,0},0};build_psp_gu_chunks(&gw);
  assert(allocation==8 && live.size()==8 && gw.psp_gu_chunks);
  check_meshes(gw,clip,guard);
  // Translation, nonuniform scaling, rotation and reflection use local planes.
  for(int i=0;i<1000;i++) {
   float a=randomf(-3,3),sx=randomf(.2f,3),sy=randomf(.2f,3),sz=randomf(.2f,3);
   RwMatrix mat={{cosf(a)*sx,0,sinf(a)*sx},{0,sy,0},{-sinf(a)*sz,0,cosf(a)*sz},
                 {randomf(-200,200),randomf(-30,30),randomf(-100,100)}};
   if(i&1){mat.right.x=-mat.right.x;mat.right.z=-mat.right.z;}
   PspFastPlane lc[6],lg[6];transform_planes_to_local(clip,&mat,lc);transform_planes_to_local(guard,&mat,lg);
   check_meshes(gw,lc,lg);
  }
  assert(!memcmp(data,&original[0],n));build_psp_gu_chunks(&gw);assert(allocation==8);
  release(&gw);assert(live.empty());free(data);
 }
 // Differential tests of inherited masks against all six planes, away from
 // rounding boundaries. Guard-only intersections and far-plane-only masks included.
 for(int i=0;i<100000;i++) {
  PspMeshChunkBounds p={randomf(-600,600),randomf(-600,600),randomf(-100,600),
                       randomf(1,150),randomf(1,150),randomf(1,150)};
  unsigned pc=0,pg=0;int cls=classify_chunk_fast(clip,guard,p.cx,p.cy,p.cz,p.ex,p.ey,p.ez,pc,pg);
  PspMeshChunkBounds c={p.cx+randomf(-.5f,.5f)*p.ex,p.cy+randomf(-.5f,.5f)*p.ey,p.cz+randomf(-.5f,.5f)*p.ez,
                       p.ex*.25f,p.ey*.25f,p.ez*.25f};
  unsigned cc=0,cg=0;
  if(cls<0)assert(classify_chunk_fast(clip,guard,c.cx,c.cy,c.cz,c.ex,c.ey,c.ez,cc,cg)<0);
  else {
   verify(clip,guard,c,pc,pg);
   if(cls==1 && pg==0) {
    int ccls=classify_chunk_fast(clip,guard,c.cx,c.cy,c.cz,c.ex,c.ey,c.ez,cc,cg);
    bool out=is_chunk_outside_masked(clip,c.cx,c.cy,c.cz,c.ex,c.ey,c.ez,pc);
    assert(out==(ccls<0));
   }
  }
 }
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            d = Path(tmp)
            for indexed in (False, True):
                raw = ps2_geometry._build_psp_gu_geom_chunk(points, [(0., 0.)]*len(points),
                    [(255,)*4]*len(points), [(0., 1., 0.)]*len(points), draws,
                    ps2_geometry.RW_DEFAULT_VERSION, indexed=indexed)[12:]
                (d/f'{int(indexed)}.bin').write_bytes(raw)
            (d/'test.cpp').write_text(code)
            result = subprocess.run(['g++', '-std=c++98', '-O2', '-Wall', '-Wextra', '-Werror',
                '-fsanitize=address,undefined', '-I', str(ROOT/'src/port/include'),
                str(d/'test.cpp'), '-o', str(d/'test')], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            result = subprocess.run([str(d/'test'), str(d/'0.bin'), str(d/'1.bin')], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)


if __name__ == '__main__':
    unittest.main()
