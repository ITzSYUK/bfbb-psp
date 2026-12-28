// Host unit test for RpAtomicForAllIntersections with RpCollBSPTree (0x011D) vs linear scan.
// Compiled with g++ -std=c++98 -fsanitize=address,undefined against minimal RW stubs + real rw_collision.cpp.
#include <assert.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <algorithm>
#include <vector>

#include "rw_psp_internal.h"
#include <rpcollis.h>
#include <rpcollbsptree.h>
#include <rtintsec.h>

extern "C" {
RwInt32 _rpCollisionGeometryDataOffset = (RwInt32)offsetof(PspGeometryWrap, coll_data);
RwMatrix* RwFrameGetLTM(RwFrame* frame) { return frame ? &frame->ltm : NULL; }
}

#include "../../src/port/rw/rw_collision.cpp"

namespace
{
struct HitRecord
{
    RwInt32 index;
    float dist;
    float nx, ny, nz;
};

struct HitCollector
{
    std::vector<HitRecord> hits;
    int max_hits;
};

static RpCollisionTriangle* collect_cb(RpIntersection*, RpCollisionTriangle* tri, RwReal dist, void* data)
{
    HitCollector* col = (HitCollector*)data;
    HitRecord r;
    r.index = tri->index;
    r.dist = dist;
    r.nx = tri->normal.x;
    r.ny = tri->normal.y;
    r.nz = tri->normal.z;
    col->hits.push_back(r);
    if (col->max_hits > 0 && (int)col->hits.size() >= col->max_hits) return NULL;
    return tri;
}

static bool hit_less(const HitRecord& a, const HitRecord& b)
{
    return a.index < b.index;
}

// Build a 4x4 grid of quads (32 triangles) in XZ plane with varied heights in Y,
// plus a valid 3-level binary RpCollBSPTree (7 branch nodes, 8 leaf nodes).
struct GridFixture
{
    PspGeometryWrap gw;
    RpAtomic atomic;
    RwFrame frame;
    RpMorphTarget mt;
    RwV3d verts[25];
    RpTriangle tris[32];
    RpCollisionData colldata;
    RpCollBSPTree tree;
    RpCollBSPBranchNode branches[7];
    RpCollBSPLeafNode leaves[8];
    RwUInt16 tmap[32];

    GridFixture()
    {
        memset(&gw, 0, sizeof(gw));
        memset(&atomic, 0, sizeof(atomic));
        memset(&frame, 0, sizeof(frame));
        memset(&mt, 0, sizeof(mt));
        memset(&colldata, 0, sizeof(colldata));
        memset(&tree, 0, sizeof(tree));

        for (int iz = 0; iz <= 4; ++iz)
        {
            for (int ix = 0; ix <= 4; ++ix)
            {
                RwV3d& v = verts[iz * 5 + ix];
                v.x = (float)ix * 2.0f - 4.0f; // [-4, +4]
                v.z = (float)iz * 2.0f - 4.0f; // [-4, +4]
                v.y = 0.25f * sinf((float)(ix + iz));
            }
        }

        // Group triangles by 8 spatial buckets (2x4 cells, 4 tris per leaf):
        // x in [-4,0] vs [0,4], z in [-4,-2], [-2,0], [0,2], [2,4]
        int ti = 0;
        for (int cz = 0; cz < 4; ++cz)
        {
            for (int cx = 0; cx < 4; ++cx)
            {
                RwUInt16 i00 = (RwUInt16)(cz * 5 + cx);
                RwUInt16 i10 = (RwUInt16)(cz * 5 + cx + 1);
                RwUInt16 i01 = (RwUInt16)((cz + 1) * 5 + cx);
                RwUInt16 i11 = (RwUInt16)((cz + 1) * 5 + cx + 1);
                tris[ti].vertIndex[0] = i00;
                tris[ti].vertIndex[1] = i10;
                tris[ti].vertIndex[2] = i11;
                ++ti;
                tris[ti].vertIndex[0] = i00;
                tris[ti].vertIndex[1] = i11;
                tris[ti].vertIndex[2] = i01;
                ++ti;
            }
        }
        assert(ti == 32);

        // Assign 4 tris per leaf: leaf = (half_x * 4 + cz)
        int cursor = 0;
        for (int hx = 0; hx < 2; ++hx)
        {
            for (int cz = 0; cz < 4; ++cz)
            {
                int leaf_id = hx * 4 + cz;
                leaves[leaf_id].firstPolygon = (RwUInt16)cursor;
                leaves[leaf_id].numPolygons = 4;
                for (int dx = 0; dx < 2; ++dx)
                {
                    int cx = hx * 2 + dx;
                    int cell_tri = (cz * 4 + cx) * 2;
                    tmap[cursor++] = (RwUInt16)cell_tri;
                    tmap[cursor++] = (RwUInt16)(cell_tri + 1);
                }
            }
        }
        assert(cursor == 32);

        // Branch 0: split X at 0.0 -> left=branch 1 (x<=0), right=branch 2 (x>=0)
        branches[0].type = 0; // X
        branches[0].leftType = 2; branches[0].leftNode = 1; branches[0].leftValue = 0.0f;
        branches[0].rightType = 2; branches[0].rightNode = 2; branches[0].rightValue = 0.0f;

        // Branch 1 (x<=0): split Z at 0.0 -> left=branch 3, right=branch 4
        branches[1].type = 8; // Z
        branches[1].leftType = 2; branches[1].leftNode = 3; branches[1].leftValue = 0.0f;
        branches[1].rightType = 2; branches[1].rightNode = 4; branches[1].rightValue = 0.0f;

        // Branch 2 (x>=0): split Z at 0.0 -> left=branch 5, right=branch 6
        branches[2].type = 8; // Z
        branches[2].leftType = 2; branches[2].leftNode = 5; branches[2].leftValue = 0.0f;
        branches[2].rightType = 2; branches[2].rightNode = 6; branches[2].rightValue = 0.0f;

        // Branch 3 (x<=0, z<=0): split Z at -2.0 -> leaf 0, leaf 1
        branches[3].type = 8;
        branches[3].leftType = 1; branches[3].leftNode = 0; branches[3].leftValue = -2.0f;
        branches[3].rightType = 1; branches[3].rightNode = 1; branches[3].rightValue = -2.0f;

        // Branch 4 (x<=0, z>=0): split Z at 2.0 -> leaf 2, leaf 3
        branches[4].type = 8;
        branches[4].leftType = 1; branches[4].leftNode = 2; branches[4].leftValue = 2.0f;
        branches[4].rightType = 1; branches[4].rightNode = 3; branches[4].rightValue = 2.0f;

        // Branch 5 (x>=0, z<=0): split Z at -2.0 -> leaf 4, leaf 5
        branches[5].type = 8;
        branches[5].leftType = 1; branches[5].leftNode = 4; branches[5].leftValue = -2.0f;
        branches[5].rightType = 1; branches[5].rightNode = 5; branches[5].rightValue = -2.0f;

        // Branch 6 (x>=0, z>=0): split Z at 2.0 -> leaf 6, leaf 7
        branches[6].type = 8;
        branches[6].leftType = 1; branches[6].leftNode = 6; branches[6].leftValue = 2.0f;
        branches[6].rightType = 1; branches[6].rightNode = 7; branches[6].rightValue = 2.0f;

        tree.numLeafNodes = 8;
        tree.branchNodes = branches;
        tree.leafNodes = leaves;
        colldata.tree = &tree;
        colldata.triangleMap = tmap;

        mt.verts = verts;
        mt.boundingSphere.center.x = 0.0f;
        mt.boundingSphere.center.y = 0.0f;
        mt.boundingSphere.center.z = 0.0f;
        mt.boundingSphere.radius = 6.0f;

        gw.geom.numVertices = 25;
        gw.geom.numTriangles = 32;
        gw.geom.triangles = tris;
        gw.geom.morphTarget = &mt;
        gw.coll_data = &colldata;

        frame.ltm.right.x = 1.0f;
        frame.ltm.up.y = 1.0f;
        frame.ltm.at.z = 1.0f;

        atomic.geometry = &gw.geom;
        atomic.object.object.parent = &frame;
    }

    void compare_query(RpIntersection& isx)
    {
        HitCollector bsp_hits;
        bsp_hits.max_hits = 0;
        gw.coll_data = &colldata;
        RpAtomicForAllIntersections(&atomic, &isx, collect_cb, &bsp_hits);

        HitCollector lin_hits;
        lin_hits.max_hits = 0;
        gw.coll_data = NULL;
        RpAtomicForAllIntersections(&atomic, &isx, collect_cb, &lin_hits);
        gw.coll_data = &colldata;

        std::sort(bsp_hits.hits.begin(), bsp_hits.hits.end(), hit_less);
        std::sort(lin_hits.hits.begin(), lin_hits.hits.end(), hit_less);

        assert(bsp_hits.hits.size() == lin_hits.hits.size());
        for (size_t i = 0; i < bsp_hits.hits.size(); ++i)
        {
            assert(bsp_hits.hits[i].index == lin_hits.hits[i].index);
            assert(fabsf(bsp_hits.hits[i].dist - lin_hits.hits[i].dist) < 1e-5f);
            assert(fabsf(bsp_hits.hits[i].nx - lin_hits.hits[i].nx) < 1e-5f);
            assert(fabsf(bsp_hits.hits[i].ny - lin_hits.hits[i].ny) < 1e-5f);
            assert(fabsf(bsp_hits.hits[i].nz - lin_hits.hits[i].nz) < 1e-5f);
        }
    }
};

static void test_identity_queries()
{
    GridFixture f;
    int sphere_hits = 0;
    for (int ix = -5; ix <= 5; ++ix)
    {
        for (int iz = -5; iz <= 5; ++iz)
        {
            RpIntersection isx;
            memset(&isx, 0, sizeof(isx));
            isx.type = rpINTERSECTSPHERE;
            isx.t.sphere.center.x = (float)ix * 0.9f;
            isx.t.sphere.center.y = 0.2f;
            isx.t.sphere.center.z = (float)iz * 0.9f;
            isx.t.sphere.radius = 0.75f;
            f.compare_query(isx);

            HitCollector c; c.max_hits = 0;
            RpAtomicForAllIntersections(&f.atomic, &isx, collect_cb, &c);
            if (!c.hits.empty()) ++sphere_hits;
        }
    }
    assert(sphere_hits > 40);

    // Line queries: hitting from above, below, diagonal, outside bounding sphere, inside sphere miss
    const float lines[][6] = {
        { -3.1f,  2.0f, -3.1f, -3.1f, -2.0f, -3.1f },
        {  2.5f, -2.0f,  1.2f,  2.5f,  2.0f,  1.2f },
        { -3.5f,  1.0f, -3.5f,  3.5f, -1.0f,  3.5f },
        {  0.0f,  3.0f,  0.0f,  0.0f, -3.0f,  0.0f }, // right on split boundary!
        { 12.0f,  2.0f, 12.0f, 12.0f, -2.0f, 12.0f }, // coarse bounding-sphere reject
        {  0.0f,  3.5f,  0.0f,  1.0f,  3.5f,  1.0f }  // inside bounding sphere, misses mesh
    };
    int line_hits = 0;
    for (size_t i = 0; i < sizeof(lines) / sizeof(lines[0]); ++i)
    {
        RpIntersection isx;
        memset(&isx, 0, sizeof(isx));
        isx.type = rpINTERSECTLINE;
        isx.t.line.start.x = lines[i][0]; isx.t.line.start.y = lines[i][1]; isx.t.line.start.z = lines[i][2];
        isx.t.line.end.x   = lines[i][3]; isx.t.line.end.y   = lines[i][4]; isx.t.line.end.z   = lines[i][5];
        f.compare_query(isx);

        HitCollector c; c.max_hits = 0;
        RpAtomicForAllIntersections(&f.atomic, &isx, collect_cb, &c);
        if (!c.hits.empty()) ++line_hits;
    }
    assert(line_hits == 4);

    // Box queries
    const float boxes[][6] = {
        { -3.5f, -1.0f, -3.5f, -1.5f, 1.0f, -1.5f },
        { -0.5f, -1.0f, -0.5f,  0.5f, 1.0f,  0.5f },
        {  2.1f, -1.0f,  2.1f,  3.9f, 1.0f,  3.9f },
        {  5.0f, -1.0f,  5.0f,  7.0f, 1.0f,  7.0f }
    };
    int box_hits = 0;
    for (size_t i = 0; i < sizeof(boxes) / sizeof(boxes[0]); ++i)
    {
        RpIntersection isx;
        memset(&isx, 0, sizeof(isx));
        isx.type = rpINTERSECTBOX;
        isx.t.box.inf.x = boxes[i][0]; isx.t.box.inf.y = boxes[i][1]; isx.t.box.inf.z = boxes[i][2];
        isx.t.box.sup.x = boxes[i][3]; isx.t.box.sup.y = boxes[i][4]; isx.t.box.sup.z = boxes[i][5];
        f.compare_query(isx);

        HitCollector c; c.max_hits = 0;
        RpAtomicForAllIntersections(&f.atomic, &isx, collect_cb, &c);
        if (!c.hits.empty()) ++box_hits;
    }
    assert(box_hits == 3);

    // Early callback termination (returns NULL after 1 hit)
    {
        RpIntersection isx;
        memset(&isx, 0, sizeof(isx));
        isx.type = rpINTERSECTSPHERE;
        isx.t.sphere.center.x = 0.0f; isx.t.sphere.center.y = 0.0f; isx.t.sphere.center.z = 0.0f;
        isx.t.sphere.radius = 5.0f;
        HitCollector c; c.max_hits = 1;
        RpAtomicForAllIntersections(&f.atomic, &isx, collect_cb, &c);
        assert(c.hits.size() == 1);
    }
}

static void test_transformed_atomic()
{
    GridFixture f;
    // Rotate 90 degrees around Y, scale by 2.0, translate by (10, -5, 20)
    memset(&f.frame.ltm, 0, sizeof(f.frame.ltm));
    f.frame.ltm.right.z = -2.0f;
    f.frame.ltm.up.y    =  2.0f;
    f.frame.ltm.at.x    =  2.0f;
    f.frame.ltm.pos.x   = 10.0f;
    f.frame.ltm.pos.y   = -5.0f;
    f.frame.ltm.pos.z   = 20.0f;

    RpIntersection sph;
    memset(&sph, 0, sizeof(sph));
    sph.type = rpINTERSECTSPHERE;
    sph.t.sphere.center.x = 12.0f; sph.t.sphere.center.y = -4.8f; sph.t.sphere.center.z = 18.0f;
    sph.t.sphere.radius = 1.5f;
    f.compare_query(sph);

    RpIntersection line;
    memset(&line, 0, sizeof(line));
    line.type = rpINTERSECTLINE;
    line.t.line.start.x = 11.0f; line.t.line.start.y = -2.0f; line.t.line.start.z = 19.0f;
    line.t.line.end.x   = 11.0f; line.t.line.end.y   = -8.0f; line.t.line.end.z   = 19.0f;
    f.compare_query(line);

    RpIntersection box;
    memset(&box, 0, sizeof(box));
    box.type = rpINTERSECTBOX;
    box.t.box.inf.x = 9.0f;  box.t.box.inf.y = -6.0f; box.t.box.inf.z = 17.0f;
    box.t.box.sup.x = 13.0f; box.t.box.sup.y = -4.0f; box.t.box.sup.z = 21.0f;
    f.compare_query(box);
}
static void test_non_uniform_scale_and_anim_coll_bypass()
{
    GridFixture f;
    // C4: non-uniform scale (sx=2.0, sy=0.5, sz=4.0), translate (10, 5, -20).
    // Local point (1.0, 0.2, -1.5) maps to world (12.0, 5.1, -26.0).
    memset(&f.frame.ltm, 0, sizeof(f.frame.ltm));
    f.frame.ltm.right.x = 2.0f;
    f.frame.ltm.up.y    = 0.5f;
    f.frame.ltm.at.z    = 4.0f;
    f.frame.ltm.pos.x   = 10.0f;
    f.frame.ltm.pos.y   = 5.0f;
    f.frame.ltm.pos.z   = -20.0f;

    RpIntersection line;
    memset(&line, 0, sizeof(line));
    line.type = rpINTERSECTLINE;
    line.t.line.start.x = 12.0f; line.t.line.start.y = 6.0f; line.t.line.start.z = -26.0f;
    line.t.line.end.x   = 12.0f; line.t.line.end.y   = 4.0f; line.t.line.end.z   = -26.0f;
    HitCollector c; c.max_hits = 0;
    RpAtomicForAllIntersections(&f.atomic, &line, collect_cb, &c);
    assert(!c.hits.empty());
    f.compare_query(line);

    // Sphere query near scaled-down Y axis / scaled-up Z axis must also match brute-force.
    RpIntersection sph;
    memset(&sph, 0, sizeof(sph));
    sph.type = rpINTERSECTSPHERE;
    sph.t.sphere.center.x = 12.0f; sph.t.sphere.center.y = 5.4f; sph.t.sphere.center.z = -26.0f;
    sph.t.sphere.radius = 0.6f;
    c.hits.clear();
    RpAtomicForAllIntersections(&f.atomic, &sph, collect_cb, &c);
    assert(!c.hits.empty());

    // C3: animated vertices moved outside the rest-pose bounding sphere must still hit.
    GridFixture a;
    RwV3d rest_dummy;
    memset(&rest_dummy, 0, sizeof(rest_dummy));
    a.gw.coll_rest_verts = &rest_dummy; // verts != coll_rest_verts -> animated pose active
    a.mt.boundingSphere.center.x = 0.0f;
    a.mt.boundingSphere.center.y = 0.0f;
    a.mt.boundingSphere.center.z = 0.0f;
    a.mt.boundingSphere.radius = 0.1f; // artificially tiny rest-pose sphere
    a.gw.coll_data = NULL; // bypass stream BSP so we test animated coarse reject directly
    RpIntersection anim_line;
    memset(&anim_line, 0, sizeof(anim_line));
    anim_line.type = rpINTERSECTLINE;
    anim_line.t.line.start.x = 3.0f; anim_line.t.line.start.y = 2.0f; anim_line.t.line.start.z = 3.0f;
    anim_line.t.line.end.x   = 3.0f; anim_line.t.line.end.y   = -2.0f; anim_line.t.line.end.z   = 3.0f;
    c.hits.clear();
    RpAtomicForAllIntersections(&a.atomic, &anim_line, collect_cb, &c);
    assert(!c.hits.empty());
    // When coll_rest_verts == verts (static rest pose), tiny rest-pose sphere rejects as before.
    a.gw.coll_rest_verts = a.mt.verts;
    c.hits.clear();
    RpAtomicForAllIntersections(&a.atomic, &anim_line, collect_cb, &c);
    assert(c.hits.empty());
    // Restore stream BSP pointer so fixture state stays consistent.
    a.gw.coll_data = &a.colldata;
}
} // namespace

int main()
{
    test_identity_queries();
    test_transformed_atomic();
    test_non_uniform_scale_and_anim_coll_bypass();
    printf("rw_collision_bsp: all tests passed\n");
    return 0;
}
