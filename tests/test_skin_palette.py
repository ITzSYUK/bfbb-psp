"""Compare compact GE palette weights with the original RpSkin bone space."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


class SkinPaletteTests(unittest.TestCase):
    def test_real_submit_keeps_palette_slots_and_resets_each_atomic(self):
        if not shutil.which("g++"):
            self.skipTest("Host G++ unavailable; run in WSL")
        root = Path(__file__).resolve().parents[1]
        source = (root / "src/port/rw/rw_gu.cpp").read_text()
        fn_start = source.index("static void render_skinned_atomic_f32_w8(")
        start = source.index("    ensure_tex_uv_f32();", fn_start)
        end = source.index("\n}\n", start)
        fixture = r'''
#include "psp_skin_palette.h"
#include "psp_skin_compact.h"
#include <assert.h>
#include <string.h>
struct Vec4 {float x,y,z,w;};
struct ScePspFMatrix4 {Vec4 x,y,z,w;};
struct RwTexture {void* raster;unsigned filterAddressing;};
struct RpMaterial {RwTexture* texture;unsigned color;};
struct RpGeometry {struct {RpMaterial** materials;} matList;};
struct PspGeometryWrap {RpGeometry geom;unsigned skin_hw_batch_count;
 PspSkinHwBatch* skin_hw_batches;void* skin_hw_batch_verts;
 uint8_t skin_hw_compact;PspGuQuant16 skin_hw_quant;};
struct Stats {unsigned skin_bone_uploads,skin_bone_reuses,skin_batch_refs,
 skin_batch_vertices,skin_batch_weights,skin_batch_bytes,draws,submitted_tris,
 skinned_draws,hw_skinned_draws,skin_us;} s_cur_stats;
static bool s_skin_submit_optimized;
static ScePspFMatrix4 s_bone_mats[64];
struct PspGuBoneSlotCache {const void* hier;const void* inv;uint32_t bone_epoch;uint8_t bone_idx;uint8_t valid;};
static PspGuBoneSlotCache s_gu_bone_slots[8];
static uint32_t s_bone_mat_epoch[64];
static uint32_t s_bone_cache_gen=1;
static void* hier_mats=(void*)1;
static void* inv_binds=(void*)2;
static bool bake_model_ltm=false;
static unsigned slots[8],draw_index,pose;
static PspGeometryWrap* current;
#define GU_WEIGHT_32BITF 1
#define GU_WEIGHT_8BIT 64
#define GU_WEIGHTS(n) ((n)<<16)
#define GU_TEXTURE_32BITF 2
#define GU_TEXTURE_16BIT 128
#define GU_COLOR_8888 4
#define GU_VERTEX_32BITF 8
#define GU_VERTEX_16BIT 256
#define GU_TRANSFORM_3D 16
#define GU_INDEX_16BIT 32
#define GU_TRIANGLES 3
void sceGuBoneMatrix(unsigned slot,const ScePspFMatrix4* matrix) {slots[slot]=(unsigned)matrix->w.x;}
static inline void upload_gu_bone_slot(unsigned slot,uint8_t bone_idx,const void* hier,const void* inv,bool allow_reuse,const ScePspFMatrix4* mat) {
 PspGuBoneSlotCache& sc=s_gu_bone_slots[slot];
 uint32_t ep=s_bone_mat_epoch[bone_idx];
 if (allow_reuse && sc.valid && sc.hier==hier && sc.inv==inv && sc.bone_idx==bone_idx && sc.bone_epoch==ep && ep!=0) {
  ++s_cur_stats.skin_bone_reuses; return;
 }
 sceGuBoneMatrix(slot,mat);
 if (allow_reuse && hier && inv && ep!=0) { sc.hier=hier; sc.inv=inv; sc.bone_epoch=ep; sc.bone_idx=bone_idx; sc.valid=1; }
 else sc.valid=0;
 ++s_cur_stats.skin_bone_uploads;
}
void upload_gu_bone_batch(const uint8_t* bone_indices, unsigned bone_count, const void* hier, const void* inv, bool allow_reuse, const ScePspFMatrix4* bone_mats) {
 for (unsigned b = 0; b < bone_count; ++b) upload_gu_bone_slot(b, bone_indices[b], hier, inv, allow_reuse, &bone_mats[bone_indices[b]]);
}
void bind_psp_raster_fast(void*,unsigned) {}
static bool s_hw_mod_enabled=false;
void disable_hw_modulate() {s_hw_mod_enabled=false;}
void set_hw_modulate(const unsigned*) {}
void set_quant_uv(float,float,float) {}
void reset_quant_uv() {}
static inline void ensure_tex_uv_f32() {}
static void render_skinned_atomic_q16_v4(PspGeometryWrap*, RpGeometry*, const void*, const void*, const ScePspFMatrix4*, const void*, bool, bool, bool, uint64_t) { assert(false && "unexpected v4 path"); }
uint64_t platform_time_us() {return 0;}
void sceGumUpdateMatrix() {}
void sceGuDrawArray(int prim,int type,int count,const void* indices,const void* vertices) {
 const PspSkinHwBatch& b=current->skin_hw_batches[draw_index++];
 assert(prim==GU_TRIANGLES && count==(int)b.count);
 unsigned weights=s_skin_submit_optimized?b.bone_count:8;
 assert((unsigned)(type>>16)==weights);
 const bool expect_w8=(current->skin_hw_compact==2u);
 assert(bool(type&GU_WEIGHT_8BIT)==expect_w8);
 assert(bool(type&GU_WEIGHT_32BITF)==!expect_w8);
 for(unsigned i=0;i<b.bone_count;i++)assert(slots[i]==pose+b.bones[i]);
 const char* base=(const char*)current->skin_hw_batch_verts;
 assert(vertices==base+b.vertex_offset);
 assert(indices==(s_skin_submit_optimized?base+b.index_offset:0));
 assert(bool(type&GU_INDEX_16BIT)==s_skin_submit_optimized);
}
void submit(PspGeometryWrap* gw) {
 RpGeometry* geom=&gw->geom;void* hw_vertices=gw->skin_hw_batch_verts;
 const bool profile_active=true;
 const bool time_skin=false;const uint64_t t_skin0=0;
'''
        main = r'''
}
int main() {
 PspSkinHwBatch batches[3]={};char payload[4096];
 RpMaterial material={};RpMaterial* materials[]={&material};
 PspGeometryWrap gw={};gw.geom.matList.materials=materials;
 gw.skin_hw_batch_count=3;gw.skin_hw_batches=batches;gw.skin_hw_batch_verts=payload;
 gw.skin_hw_quant.pos_scale=1.0f;gw.skin_hw_quant.uv_scale=1.0f;
 const unsigned palette[3][3]={{0,1,2},{0,1,4},{1,2,0}};
 for(unsigned i=0;i<3;i++) {
  batches[i].bone_count=i==2?2:3;batches[i].count=6;batches[i].vertex_count=4;
  batches[i].vertex_offset=i*256;batches[i].index_offset=i*256+128;
  for(unsigned k=0;k<batches[i].bone_count;k++)batches[i].bones[k]=palette[i][k];
 }
 current=&gw;
 for(unsigned mode=0;mode<2;mode++) {
  s_skin_submit_optimized=mode!=0;gw.skin_hw_compact=mode?2u:0u;memset(&s_cur_stats,0,sizeof(s_cur_stats));
  memset(s_gu_bone_slots,0,sizeof(s_gu_bone_slots));
  for(unsigned draw=0;draw<2;draw++) {
   pose=draw*100;s_bone_cache_gen++;
   for(unsigned i=0;i<64;i++){memset(&s_bone_mats[i],0,sizeof(ScePspFMatrix4));s_bone_mats[i].w.x=(float)(pose+i);s_bone_mat_epoch[i]=s_bone_cache_gen;}
   draw_index=0;submit(&gw);assert(draw_index==3);
  }
  assert(s_cur_stats.skin_bone_uploads==(mode?12u:16u));
  assert(s_cur_stats.skin_bone_reuses==(mode?4u:0u));
  assert(s_cur_stats.draws==6 && s_cur_stats.submitted_tris==12);
  assert(s_cur_stats.skin_batch_weights==(mode?96u:288u));
  // 2 draws * 3 batches: mode 1 uses 28B/vert (nb<=4) * 4 verts + 6*2B idx = 124B/batch -> 744B.
  // mode 0 uses 56B/vert * 4 verts = 224B/batch -> 1344B.
  assert(s_cur_stats.skin_batch_bytes==(mode?744u:1344u));
 }
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            src, exe = Path(tmp) / "submit.cpp", Path(tmp) / "submit"
            src.write_text(fixture + source[start:end] + main)
            subprocess.run(["g++", "-O2", "-fsanitize=address,undefined", "-fno-pie", "-no-pie",
                            "-I", str(root / "src/port/include"), str(src), "-o", str(exe)],
                           check=True, capture_output=True)
            result = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)

    def test_real_batch_builder_payload_and_allocation_failures(self):
        if not shutil.which("g++"):
            self.skipTest("Host G++ unavailable; run in WSL")
        root = Path(__file__).resolve().parents[1]
        source = (root / "src/port/rw/rw_gu.cpp").read_text()
        start = source.index("static void build_skin_hw_batches(")
        end = source.index("\nvoid build_skin_cache(", start)
        fixture = r'''
#include "psp_skin_palette.h"
#include "psp_skin_compact.h"
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <assert.h>
struct RwV3d {float x,y,z;};struct UV {float u,v;};
struct Morph {RwV3d* verts;};
struct RpSkin {unsigned numBones;uint32_t* vertexBoneIndices;float (*vertexBoneWeights)[4];};
struct RpGeometry {int numVertices;Morph* morphTarget;UV* texCoords[1];};
struct BfVertex {float u,v;uint32_t color;float x,y,z;};
struct PspGeometryWrap {
 RpGeometry geom;RpSkin* skin;unsigned skin_morph_dynamic;uint32_t* skin_baked_colors;
 PspSkinHwBatch* skin_hw_batches;void* skin_hw_batch_verts;unsigned skin_hw_batch_count;
 uint8_t skin_hw_compact;PspGuQuant16 skin_hw_quant;
};
static unsigned live,calls,fail_at;
static bool s_skin_submit_optimized;
static bool s_skin_w8_enabled=true;
void* RwMalloc(size_t n) {if(++calls==fail_at)return 0;void* p=malloc(n);if(p)++live;return p;}
void RwFree(void* p) {assert(p && live);--live;free(p);}
void sceKernelDcacheWritebackRange(void*,size_t) {}
'''
        main = r'''
int main() {
 RwV3d positions[12];UV uv[12];uint32_t colors[12],bones[12];float weights[12][4];
 uint16_t indices[18]={11,10,9,11,9,8,7,6,5,7,5,4,3,2,1,3,1,0};
 uint32_t offsets[1]={0},counts[1]={18};
 for(unsigned i=0;i<12;i++) {
  positions[i].x=i;positions[i].y=2*i;positions[i].z=-float(i);
  uv[i].u=i/12.0f;uv[i].v=0.5f;colors[i]=0xaabb0000+i;bones[i]=i;
  for(unsigned k=0;k<4;k++)weights[i][k]=k==0?1.0f:0.0f;
 }
 Morph morph={positions};RpSkin skin={44,bones,weights};
 for(unsigned mode=0;mode<3;mode++) for(fail_at=0;fail_at<=(mode?4u:3u);fail_at++) {
  s_skin_submit_optimized=mode!=0;
  s_skin_w8_enabled=(mode==2);
  const bool use_w8=(mode==2);
  PspGeometryWrap gw={};gw.geom.numVertices=12;gw.geom.morphTarget=&morph;
  gw.geom.texCoords[0]=uv;gw.skin=&skin;gw.skin_baked_colors=colors;calls=0;
  build_skin_hw_batches(&gw,indices,offsets,counts,1,18);
  if(fail_at) {assert(live==0 && gw.skin_hw_batch_count==0);continue;}
  assert(gw.skin_hw_batch_count==2 && live==2);
  assert(gw.skin_hw_compact==(use_w8?2u:0u));
  for(unsigned bi=0;bi<2;bi++) {
   const PspSkinHwBatch& batch=gw.skin_hw_batches[bi];
   assert(batch.bone_count==(bi?4:8) && batch.count==(bi?6:12));
   assert(batch.vertex_count==(mode?(bi?4:8):batch.count));
   unsigned slots=mode?batch.bone_count:8;
   unsigned w_bytes=use_w8?psp_skin_w8_tail_off(slots):(slots*4u);
   unsigned stride=24u+w_bytes;
   for(unsigned i=batch.first;i<batch.first+batch.count;i++) {
    unsigned local=i-batch.first;
    if(mode)local=((const uint16_t*)((const char*)gw.skin_hw_batch_verts+batch.index_offset))[local];
    assert(local<batch.vertex_count);
    const uint8_t* raw=(const uint8_t*)gw.skin_hw_batch_verts+batch.vertex_offset+local*stride;
    if(use_w8) {
     unsigned sum=0;
     for(unsigned slot=0;slot<slots;slot++) {
      sum+=raw[slot];
      if(raw[slot])assert(slot<batch.bone_count && batch.bones[slot]==indices[i]);
     }
     for(unsigned pad=slots;pad<w_bytes;pad++) assert(raw[pad]==0);
     assert(sum==128u);
    } else {
     const float* w=(const float*)raw;float sum=0;
     for(unsigned slot=0;slot<slots;slot++) {
      sum+=w[slot];
      if(w[slot])assert(slot<batch.bone_count && batch.bones[slot]==indices[i]);
     }
     assert(sum==1);
    }
    const BfVertex* v=(const BfVertex*)(raw+w_bytes);
    assert(v->x==positions[indices[i]].x && v->y==positions[indices[i]].y &&
           v->z==positions[indices[i]].z && v->color==colors[indices[i]] &&
           v->u==uv[indices[i]].u && v->v==uv[indices[i]].v);
   }
  }
  RwFree(gw.skin_hw_batches);RwFree(gw.skin_hw_batch_verts);assert(live==0);
 }
 // Mixed weights, repeated indices and material boundaries, including an empty
 // material. Verify every expanded triangle against the original bone space in both W8 and F32.
 RwV3d p[128];UV t[128];uint32_t c[128],b[128];float w[128][4];uint16_t refs[768];
 uint32_t off[3]={0,384,384},cnt[3]={384,0,384};
 unsigned seed=93;fail_at=0;s_skin_submit_optimized=true;
 for(unsigned trial=0;trial<20;trial++) {
  s_skin_w8_enabled=(trial&1)==0;
  const bool use_w8=s_skin_w8_enabled;
  for(unsigned v=0;v<128;v++) {
   p[v].x=v*0.25f;p[v].y=trial;p[v].z=-float(v);
   t[v].u=v*0.1f;t[v].v=trial*0.01f;c[v]=0xaabb0000+v;
   b[v]=(v%44)|(((v+7)%44)<<8);w[v][0]=0.25f;w[v][1]=0.75f;
   w[v][2]=w[v][3]=0;
   if(v%17==0)w[v][0]=w[v][1]=0;
  }
  for(unsigned i=0;i<768;i++) {seed=seed*1664525u+1013904223u;refs[i]=(seed>>16)%128;}
  uint16_t original[768];memcpy(original,refs,sizeof(refs));
  Morph m={p};RpSkin sk={44,b,w};PspGeometryWrap gw={};
  gw.geom.numVertices=128;gw.geom.morphTarget=&m;gw.geom.texCoords[0]=t;
  gw.skin=&sk;gw.skin_baked_colors=c;calls=0;
  build_skin_hw_batches(&gw,refs,off,cnt,3,768);
  assert(gw.skin_hw_batch_count && live==2 && gw.skin_hw_compact==(use_w8?2u:0u) && !memcmp(original,refs,sizeof(refs)));
  unsigned visited=0;
  for(unsigned bi=0;bi<gw.skin_hw_batch_count;bi++) {
   const PspSkinHwBatch& batch=gw.skin_hw_batches[bi];
   assert(batch.first==visited && batch.material==(visited<384?0u:2u));
   assert(batch.first+batch.count<=(batch.material?768u:384u));
   assert(batch.vertex_count<=batch.count && batch.vertex_offset%16==0 && batch.index_offset%16==0);
   const uint8_t* base=(const uint8_t*)gw.skin_hw_batch_verts;
   const uint16_t* idx=(const uint16_t*)(base+batch.index_offset);
   const unsigned w_bytes=use_w8?psp_skin_w8_tail_off(batch.bone_count):(batch.bone_count*4u);
   const unsigned stride=24u+w_bytes;
   for(unsigned i=0;i<batch.count;i++) {
    assert(idx[i]<batch.vertex_count);unsigned v=refs[visited+i];
    const uint8_t* packed=base+batch.vertex_offset+idx[i]*stride;
    float expanded[64]={0};
    if(use_w8) {
     unsigned qsum=0;
     for(unsigned k=0;k<batch.bone_count;k++){qsum+=packed[k];expanded[batch.bones[k]]+=packed[k]/128.0f;}
     assert(qsum==128u);
     for(unsigned pad=batch.bone_count;pad<w_bytes;pad++) assert(packed[pad]==0);
    } else {
     const float* bw=(const float*)packed;
     for(unsigned k=0;k<batch.bone_count;k++)expanded[batch.bones[k]]+=bw[k];
    }
    for(unsigned bone=0;bone<64;bone++) {
     float expected=v%17==0 ? (bone==0?1.0f:0.0f) :
       (bone==(b[v]&255)?0.25f:0)+(bone==((b[v]>>8)&255)?0.75f:0);
     assert(fabsf(expanded[bone]-expected)<1e-6f);
    }
    const BfVertex* bv=(const BfVertex*)(packed+w_bytes);
    assert(bv->color==c[v] && bv->x==p[v].x && bv->y==p[v].y && bv->z==p[v].z &&
           bv->u==t[v].u && bv->v==t[v].v);
   }
   visited+=batch.count;
  }
  assert(visited==768);
  RwFree(gw.skin_hw_batches);RwFree(gw.skin_hw_batch_verts);assert(live==0);
 }
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "batch.cpp"
            exe = Path(tmp) / "batch"
            src.write_text(fixture + source[start:end] + main)
            subprocess.run(["g++", "-O2", "-std=c++98", "-fsanitize=address,undefined", "-fno-pie", "-no-pie",
                            "-I", str(root / "src/port/include"), str(src), "-o", str(exe)],
                           check=True, capture_output=True)
            result = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)

    def test_compact_weights_preserve_skinning_and_eight_bone_limit(self):
        if not shutil.which("g++"):
            self.skipTest("Host G++ unavailable; run in WSL")
        root = Path(__file__).resolve().parents[1]
        code = r'''
#include "psp_skin_palette.h"
#include <assert.h>
#include <math.h>
static unsigned seed=73;
static unsigned random_u32() {seed=seed*1664525u+1013904223u;return seed;}
int main() {
    uint8_t palette[8];
    uint32_t indices[256];float weights[256*4];
    const unsigned used[8]={1,2,16,23,24,31,33,43};
    for(unsigned v=0;v<256;v++) {
        indices[v]=0;
        for(unsigned k=0;k<4;k++) {
            indices[v]|=used[(random_u32()>>16)%8]<<(k*8);
            weights[v*4+k]=(random_u32()%100+1)/400.0f;
        }
    }
    unsigned n=psp_skin_build_palette(palette,44,256,indices,weights);
    assert(n==8);
    for(unsigned i=0;i<8;i++)assert(palette[i]==used[i]);
    for(unsigned v=0;v<256;v++) {
        float compact[8];
        psp_skin_palette_weights(compact,n,palette,44,indices[v],weights+v*4);
        for(unsigned axis=0;axis<3;axis++) {
            float original=0,remapped=0;
            for(unsigned k=0;k<4;k++) {
                unsigned b=(indices[v]>>(k*8))&255;
                original+=weights[v*4+k]*(b*0.3f+axis*0.7f+v*0.01f);
            }
            for(unsigned slot=0;slot<n;slot++)
                remapped+=compact[slot]*(palette[slot]*0.3f+axis*0.7f+v*0.01f);
            assert(fabsf(original-remapped)<0.0001f);
        }
    }
    uint32_t nine[9];float single[36]={0};
    for(unsigned v=0;v<9;v++){nine[v]=v;single[v*4]=1;}
    assert(psp_skin_build_palette(palette,44,9,nine,single)==0);
    uint32_t bad=0xff;float w[4]={1,0,0,0};
    assert(psp_skin_build_palette(palette,44,1,&bad,w)==1 && palette[0]==0);
    float output[8];psp_skin_palette_weights(output,1,palette,44,bad,w);assert(output[0]==1);
    float empty[4]={0,0,0,0};
    assert(psp_skin_build_palette(palette,44,1,&bad,empty)==1 && palette[0]==0);
    psp_skin_palette_weights(output,1,palette,44,bad,empty);assert(output[0]==1);
    assert(psp_skin_build_palette(palette,65,1,&bad,w)==0);
    uint64_t masks[12];uint16_t triangles[12];
    for(unsigned v=0;v<12;v++){masks[v]=(uint64_t)1<<v;triangles[v]=v;}
    PspSkinHwBatch batches[4];
    assert(psp_skin_plan_batches(0,0,triangles,0,12,masks,7)==2);
    assert(psp_skin_plan_batches(batches,4,triangles,0,12,masks,7)==2);
    assert(batches[0].first==0 && batches[0].count==6 && batches[0].material==7);
    assert(batches[1].first==6 && batches[1].count==6 && batches[1].bone_count==6);
    assert(psp_skin_plan_batches(batches,1,triangles,0,12,masks,7)==0);
    masks[0]=0x1ff;
    assert(psp_skin_plan_batches(batches,4,triangles,0,3,masks,0)==0);
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "palette.cpp"
            exe = Path(tmp) / "palette"
            src.write_text(code)
            subprocess.run(["g++", "-O2", "-std=c++98", "-fsanitize=undefined",
                            "-I", str(root / "src/port/include"), str(src), "-o", str(exe)],
                           check=True, capture_output=True)
            result = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)

    def test_greedy_palette_clustering_preserves_triangles_and_reduces_batches(self):
        if not shutil.which("g++"):
            self.skipTest("Host G++ unavailable; run in WSL")
        root = Path(__file__).resolve().parents[1]
        code = r'''
#include "psp_skin_palette.h"
#include <assert.h>
#include <stdint.h>
#include <string.h>

int main() {
    // Interleave 24 bones across 96 triangles: linear order fragments into many batches,
    // while greedy clustering packs them into <=4 batches with exact triangle preservation.
    enum { kVerts = 24, kTris = 96, kIdx = kTris * 3 };
    uint64_t vmasks[kVerts];
    for (unsigned v = 0; v < kVerts; ++v) vmasks[v] = (uint64_t)1u << v;

    uint16_t src[kIdx], dst[kIdx];
    uint8_t grp[kTris];
    for (unsigned t = 0; t < kTris; ++t) {
        unsigned base = ((t % 8u) * 3u) % kVerts;
        src[t * 3 + 0] = (uint16_t)base;
        src[t * 3 + 1] = (uint16_t)((base + 1u) % kVerts);
        src[t * 3 + 2] = (uint16_t)((base + 2u) % kVerts);
    }

    unsigned before = psp_skin_plan_batches(NULL, 0, src, 0, kIdx, vmasks, 0);
    assert(before >= 24);

    uint64_t prev_mask = 0;
    int ok = psp_skin_cluster_material(src, kIdx, vmasks, kVerts, dst, grp, &prev_mask);
    assert(ok == 1);

    unsigned after = psp_skin_plan_batches(NULL, 0, dst, 0, kIdx, vmasks, 0);
    assert(after > 0 && after <= 4 && after * 4 <= before);

    // Verify exact multiset of directed triangles (preserving winding order).
    unsigned matched[kTris];
    memset(matched, 0, sizeof(matched));
    for (unsigned i = 0; i < kTris; ++i) {
        int found = 0;
        for (unsigned j = 0; j < kTris; ++j) {
            if (!matched[j] &&
                dst[i * 3 + 0] == src[j * 3 + 0] &&
                dst[i * 3 + 1] == src[j * 3 + 1] &&
                dst[i * 3 + 2] == src[j * 3 + 2]) {
                matched[j] = 1;
                found = 1;
                break;
            }
        }
        assert(found == 1);
    }
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "cluster.cpp"
            exe = Path(tmp) / "cluster"
            src.write_text(code)
            subprocess.run(["g++", "-O2", "-std=c++98", "-Wall", "-Wextra", "-Werror",
                            "-fsanitize=address,undefined",
                            "-I", str(root / "src/port/include"), str(src), "-o", str(exe)],
                           check=True, capture_output=True)
            result = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
