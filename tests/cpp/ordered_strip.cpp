#include "psp_ordered_strip.h"
#include <assert.h>
#include <stdlib.h>
#include <stdio.h>
#include <vector>
#include <algorithm>

static void* allocate(unsigned n) { return malloc(n); }
static void* fail(unsigned) { return 0; }
struct Triangle {
    uint16_t a,b,c;
    bool operator==(const Triangle& t) const { return a==t.a && b==t.b && c==t.c; }
};
static void push(std::vector<Triangle>& out, uint16_t a, uint16_t b, uint16_t c) {
    if (a==b || b==c || c==a) return;
    // Independent canonical cyclic rotation: reversed faces remain distinct.
    if (b<a && b<c) { uint16_t t=a; a=b; b=c; c=t; }
    else if(c<a && c<b) { uint16_t t=c; c=b; b=a; a=t; }
    Triangle t={a,b,c}; out.push_back(t);
}
static void verify(const uint16_t* list,unsigned count,const uint16_t* strip,unsigned n) {
    std::vector<Triangle> expected,actual;
    for(unsigned i=0;i<count;i+=3) push(expected,list[i],list[i+1],list[i+2]);
    for(unsigned i=2;i<n;i++) {
        uint16_t a=strip[i-2],b=strip[i-1];
        if(i&1u) std::swap(a,b);
        push(actual,a,b,strip[i]);
    }
    assert(actual==expected);
}
static unsigned long long refs, saved, ranges, meshes, bytes;
static void audit(void* blob,unsigned size) {
    assert(psp_gu_geometry_valid(blob,size));
    std::vector<unsigned char> original((unsigned char*)blob,(unsigned char*)blob+size);
    const PspGuGeomData* gu=(PspGuGeomData*)blob;
    assert(!psp_ordered_strip_build(gu,0,allocate));
    assert(!psp_ordered_strip_build(gu,0xffffffffu,fail));
    PspOrderedStripCache* cache=psp_ordered_strip_build(gu,512*1024,allocate);
    assert(!memcmp(blob,&original[0],size));
    if(!cache)return;
    bytes+=cache->bytes;
    assert(!psp_ordered_strip_build(gu,cache->bytes-1,allocate));
    const PspGuMeshEntry* e=(const PspGuMeshEntry*)(gu+1);
    for(unsigned m=0;m<cache->mesh_count;m++) {
        PspOrderedStripMesh& dst=cache->meshes()[m];
        if(!dst.offsets)continue;
        ++meshes;
        const uint16_t* source=PspStaticVertices(gu,e[m]).indices;
        unsigned chunks=(e[m].vertex_count+23)/24;
        // All starts/ends used by the real 8/64-triangle culler, including the
        // final partial block, and PRIM-sized subranges of very large meshes.
        for(unsigned a=0;a<chunks;a++)for(unsigned b=a+1;b<=chunks;b++) {
            unsigned end=std::min(b*24,e[m].vertex_count),count=end-a*24,n=0;
            const uint16_t* strip=0;
            if(psp_ordered_strip_range(&dst,a*24,count,strip,n)) {
                assert(n<count && n<=65535 && !((strip-dst.elements)&1));
                verify(source+a*24,count,strip,n);++ranges;
            }
        }
        const uint16_t* strip=0;unsigned n=0;
        assert(!psp_ordered_strip_range(&dst,3,6,strip,n));
        assert(!psp_ordered_strip_range(&dst,0,0,strip,n));
        assert(!psp_ordered_strip_range(&dst,0,e[m].vertex_count+3,strip,n));
        if(psp_ordered_strip_range(&dst,0,e[m].vertex_count,strip,n)) {
            refs+=e[m].vertex_count;saved+=e[m].vertex_count-n;
        }
    }
    free(cache);
}
static unsigned rng=12345;
static unsigned random_value() {rng=rng*1664525u+1013904223u;return rng;}
int main(int argc,char** argv) {
    for(unsigned pass=0;pass<100000;pass++) {
        uint16_t list[24],out[48];
        unsigned count=(1+random_value()%8)*3;
        for(unsigned i=0;i<count;i++)list[i]=random_value()%17;
        if(pass&1) {
            // Alternating long strips, explicit ADC-like gaps, degenerates,
            // winding reversals and the maximum legal uint16 index.
            for(unsigned i=0;i<count;i+=3) {
                list[i]=(uint16_t)(65535-i/3);list[i+1]=(uint16_t)(65534-i/3);list[i+2]=(uint16_t)(65533-i/3);
                if((i/3)&1)std::swap(list[i],list[i+1]);
            }
            if(pass%3==0)list[count/3]=123;
        }
        unsigned n=psp_ordered_strip_block(list,count,out);
        assert(n<=48 && !(n&1));verify(list,count,out,n);
    }
    // Two meshes, one profitable, one disconnected fallback. Valid PSP1 v2.
    const unsigned size=32+16+28*16+48+28*3+12+6;
    unsigned char* blob=(unsigned char*)calloc(1,size);
    PspGuGeomData* gu=(PspGuGeomData*)blob;gu->magic=0x31505350;gu->version=2;gu->mesh_count=2;gu->vertex_stride=28;
    PspGuMeshEntry* e=(PspGuMeshEntry*)(gu+1);
    e[0].vertex_offset=48;e[0].flags=16;e[0].vertex_count=24;
    uint16_t* idx=(uint16_t*)(blob+psp_gu_index_offset(e[0]));
    for(unsigned i=0;i<8;i++){idx[i*3]=i;idx[i*3+1]=i+1;idx[i*3+2]=i+2;if(i&1)std::swap(idx[i*3],idx[i*3+1]);}
    e[1].vertex_offset=544;e[1].flags=3;e[1].vertex_count=3;
    uint16_t* idx2=(uint16_t*)(blob+psp_gu_index_offset(e[1]));idx2[0]=0;idx2[1]=1;idx2[2]=2;
    audit(blob,size);free(blob);
    if(argc>1) {
        refs=saved=ranges=meshes=bytes=0;
        FILE* file=fopen(argv[1],"rb");assert(file);
        unsigned n;
        while(fread(&n,4,1,file)==1) {
            void* data=malloc(n);assert(fread(data,1,n,file)==n);audit(data,n);free(data);
        }
        assert(feof(file));fclose(file);
    }
    printf("{\"meshes\":%llu,\"ranges\":%llu,\"source_refs\":%llu,\"saved_refs\":%llu,\"cache_bytes_sum\":%llu}\n",meshes,ranges,refs,saved,bytes);
}
