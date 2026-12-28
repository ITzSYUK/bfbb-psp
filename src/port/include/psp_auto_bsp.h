#ifndef BFBB_PSP_AUTO_BSP_H
#define BFBB_PSP_AUTO_BSP_H

#ifndef PSP_AUTO_BSP_NO_RW_HEADERS
#include <rpworld.h>
#include <rpcollis.h>
#include <rpcollbsptree.h>
#endif

#include <stddef.h>
#include <stdint.h>
#include <string.h>

// Lightweight iterative RpCollBSPTree builder + O(N) bottom-up refitter for
// models loaded without a RenderWare 0x011D collision BSP (e.g. JF04
// jf_shower_curtain_bind with 1,574 tris, collLev=5, anim_coll=1).
//
// Invariants matched to both traversers:
//   - rw_collision.cpp (bsp_traverse_aabb):
//       go_left  = (bmin[axis] <= br.leftValue)
//       go_right = (bmax[axis] >= br.rightValue)
//   - xCollide.cpp (_rpCollBSPTreeForAllCapsuleLeafNodeIntersections):
//       branch->type == axis * 4 (0, 4, 8), leftType/rightType == 1 (leaf) or 2 (branch),
//       max depth <= 18 (< nodeStack[33]).
//   - Pre-order branch numbering: every branch index is strictly smaller than its
//     child branch indices, so a single reverse pass refits all bounds in O(N).

enum
{
    PSP_AUTO_BSP_MIN_TRIS   = 64,
    PSP_AUTO_BSP_MAX_LEAVES = 256,
    PSP_AUTO_BSP_MAX_DEPTH  = 18,
    PSP_AUTO_BSP_LEAF_TRIS  = 8
};

struct PspAutoBspScratch
{
    RpCollBSPBranchNode branches[PSP_AUTO_BSP_MAX_LEAVES];
    RpCollBSPLeafNode   leaves[PSP_AUTO_BSP_MAX_LEAVES];
    float               lmin[PSP_AUTO_BSP_MAX_LEAVES][3];
    float               lmax[PSP_AUTO_BSP_MAX_LEAVES][3];
    float               bmin[PSP_AUTO_BSP_MAX_LEAVES][3];
    float               bmax[PSP_AUTO_BSP_MAX_LEAVES][3];
};

static inline void psp_auto_bsp_refit(RpCollisionData* cd,
                                      const RpTriangle* tris, int num_tris,
                                      const RwV3d* verts, int num_verts,
                                      PspAutoBspScratch* scratch)
{
    if (!cd || !cd->tree || !cd->tree->leafNodes || !cd->triangleMap || !tris || !verts || !scratch)
        return;
    RpCollBSPTree* tree = cd->tree;
    const uint32_t nleaf = (uint32_t)tree->numLeafNodes;
    if (nleaf == 0u || nleaf > (uint32_t)PSP_AUTO_BSP_MAX_LEAVES)
        return;
    const uint32_t nbranch = (nleaf > 1u && tree->branchNodes) ? (nleaf - 1u) : 0u;
    const RwUInt16* tmap = cd->triangleMap;

    for (uint32_t li = 0u; li < nleaf; ++li)
    {
        const RpCollBSPLeafNode& leaf = tree->leafNodes[li];
        const uint32_t first = (uint32_t)leaf.firstPolygon;
        const uint32_t end = first + (uint32_t)leaf.numPolygons;
        float mn0 =  1e30f, mn1 =  1e30f, mn2 =  1e30f;
        float mx0 = -1e30f, mx1 = -1e30f, mx2 = -1e30f;
        bool any = false;
        for (uint32_t k = first; k < end; ++k)
        {
            const int ti = (int)tmap[k];
            if (ti < 0 || ti >= num_tris) continue;
            const RpTriangle& t = tris[ti];
            for (int c = 0; c < 3; ++c)
            {
                const int vi = (int)t.vertIndex[c];
                if (vi < 0 || vi >= num_verts) continue;
                const RwV3d& v = verts[vi];
                if (v.x < mn0) mn0 = v.x;
                if (v.x > mx0) mx0 = v.x;
                if (v.y < mn1) mn1 = v.y;
                if (v.y > mx1) mx1 = v.y;
                if (v.z < mn2) mn2 = v.z;
                if (v.z > mx2) mx2 = v.z;
                any = true;
            }
        }
        if (!any)
        {
            mn0 = mn1 = mn2 = 0.0f;
            mx0 = mx1 = mx2 = 0.0f;
        }
        scratch->lmin[li][0] = mn0; scratch->lmin[li][1] = mn1; scratch->lmin[li][2] = mn2;
        scratch->lmax[li][0] = mx0; scratch->lmax[li][1] = mx1; scratch->lmax[li][2] = mx2;
    }

    for (int bi = (int)nbranch - 1; bi >= 0; --bi)
    {
        RpCollBSPBranchNode& br = tree->branchNodes[bi];
        const float* lc_min = (br.leftType == 1)  ? scratch->lmin[br.leftNode]  : scratch->bmin[br.leftNode];
        const float* lc_max = (br.leftType == 1)  ? scratch->lmax[br.leftNode]  : scratch->bmax[br.leftNode];
        const float* rc_min = (br.rightType == 1) ? scratch->lmin[br.rightNode] : scratch->bmin[br.rightNode];
        const float* rc_max = (br.rightType == 1) ? scratch->lmax[br.rightNode] : scratch->bmax[br.rightNode];
        const int axis = (int)((br.type >> 2) & 3u);
        br.leftValue  = lc_max[axis];
        br.rightValue = rc_min[axis];
        for (int a = 0; a < 3; ++a)
        {
            scratch->bmin[bi][a] = (lc_min[a] < rc_min[a]) ? lc_min[a] : rc_min[a];
            scratch->bmax[bi][a] = (lc_max[a] > rc_max[a]) ? lc_max[a] : rc_max[a];
        }
    }
}

typedef void* (*PspAutoBspAllocFn)(size_t bytes);
typedef void  (*PspAutoBspFreeFn)(void* ptr);

static inline float psp_auto_bsp_tri_centroid_axis(const RpTriangle& t, const RwV3d* verts,
                                                   int num_verts, int axis)
{
    const int i0 = (int)t.vertIndex[0];
    const int i1 = (int)t.vertIndex[1];
    const int i2 = (int)t.vertIndex[2];
    if (i0 < 0 || i0 >= num_verts || i1 < 0 || i1 >= num_verts || i2 < 0 || i2 >= num_verts)
        return 0.0f;
    if (axis == 0) return (verts[i0].x + verts[i1].x + verts[i2].x) * (1.0f / 3.0f);
    if (axis == 1) return (verts[i0].y + verts[i1].y + verts[i2].y) * (1.0f / 3.0f);
    return (verts[i0].z + verts[i1].z + verts[i2].z) * (1.0f / 3.0f);
}

static inline RpCollisionData* psp_auto_bsp_build(const RpTriangle* tris, int num_tris,
                                                  const RwV3d* verts, int num_verts,
                                                  PspAutoBspScratch* scratch,
                                                  PspAutoBspAllocFn alloc_fn,
                                                  PspAutoBspFreeFn free_fn)
{
    if (!tris || !verts || !scratch || !alloc_fn || !free_fn) return NULL;
    if (num_tris < PSP_AUTO_BSP_MIN_TRIS || num_tris > 65535 || num_verts <= 0) return NULL;

    RwUInt16* tmap = (RwUInt16*)alloc_fn((size_t)num_tris * sizeof(RwUInt16));
    if (!tmap) return NULL;
    for (int i = 0; i < num_tris; ++i) tmap[i] = (RwUInt16)i;

    uint32_t leaf_target = (uint32_t)PSP_AUTO_BSP_LEAF_TRIS;
    const uint32_t min_target = ((uint32_t)num_tris + (uint32_t)PSP_AUTO_BSP_MAX_LEAVES - 1u) /
                                (uint32_t)PSP_AUTO_BSP_MAX_LEAVES;
    if (leaf_target < min_target) leaf_target = min_target;

    struct BuildTask
    {
        uint32_t first;
        uint32_t count;
        int32_t  parent_branch;
        uint8_t  is_right;
        uint8_t  depth;
    };

    BuildTask stack[64];
    int sp = 0;
    stack[sp].first = 0u;
    stack[sp].count = (uint32_t)num_tris;
    stack[sp].parent_branch = -1;
    stack[sp].is_right = 0u;
    stack[sp].depth = 0u;
    ++sp;

    uint32_t nleaf = 0u;
    uint32_t nbranch = 0u;

    while (sp > 0)
    {
        const BuildTask task = stack[--sp];
        const bool can_split =
            (task.count > leaf_target) &&
            (task.depth < (uint8_t)PSP_AUTO_BSP_MAX_DEPTH) &&
            (sp + 2 <= 64) &&
            (nleaf + (uint32_t)sp + 2u <= (uint32_t)PSP_AUTO_BSP_MAX_LEAVES);

        if (!can_split)
        {
            const uint32_t li = nleaf++;
            scratch->leaves[li].firstPolygon = (RwUInt16)task.first;
            scratch->leaves[li].numPolygons  = (RwUInt16)task.count;
            if (task.parent_branch >= 0)
            {
                RpCollBSPBranchNode& p = scratch->branches[task.parent_branch];
                if (task.is_right) { p.rightType = 1; p.rightNode = (RwUInt16)li; }
                else               { p.leftType  = 1; p.leftNode  = (RwUInt16)li; }
            }
            continue;
        }

        // Compute centroid AABB for [first, first + count)
        float cmin[3] = {  1e30f,  1e30f,  1e30f };
        float cmax[3] = { -1e30f, -1e30f, -1e30f };
        for (uint32_t k = task.first; k < task.first + task.count; ++k)
        {
            const RpTriangle& t = tris[tmap[k]];
            const int i0 = (int)t.vertIndex[0];
            const int i1 = (int)t.vertIndex[1];
            const int i2 = (int)t.vertIndex[2];
            if (i0 < 0 || i0 >= num_verts || i1 < 0 || i1 >= num_verts || i2 < 0 || i2 >= num_verts)
                continue;
            const float cx = (verts[i0].x + verts[i1].x + verts[i2].x) * (1.0f / 3.0f);
            const float cy = (verts[i0].y + verts[i1].y + verts[i2].y) * (1.0f / 3.0f);
            const float cz = (verts[i0].z + verts[i1].z + verts[i2].z) * (1.0f / 3.0f);
            if (cx < cmin[0]) cmin[0] = cx;
            if (cx > cmax[0]) cmax[0] = cx;
            if (cy < cmin[1]) cmin[1] = cy;
            if (cy > cmax[1]) cmax[1] = cy;
            if (cz < cmin[2]) cmin[2] = cz;
            if (cz > cmax[2]) cmax[2] = cz;
        }

        const float ex = cmax[0] - cmin[0];
        const float ey = cmax[1] - cmin[1];
        const float ez = cmax[2] - cmin[2];
        int axis = 0;
        if (ey > ex && ey >= ez) axis = 1;
        else if (ez > ex && ez > ey) axis = 2;

        const float mid = 0.5f * (cmin[axis] + cmax[axis]);
        uint32_t lo = task.first;
        uint32_t hi = task.first + task.count;
        while (lo < hi)
        {
            const float c = psp_auto_bsp_tri_centroid_axis(tris[tmap[lo]], verts, num_verts, axis);
            if (c <= mid)
            {
                ++lo;
            }
            else
            {
                --hi;
                const RwUInt16 tmp = tmap[lo];
                tmap[lo] = tmap[hi];
                tmap[hi] = tmp;
            }
        }
        uint32_t left_cnt = lo - task.first;
        if (left_cnt == 0u || left_cnt == task.count)
        {
            left_cnt = task.count >> 1;
        }

        const uint32_t bi = nbranch++;
        RpCollBSPBranchNode& br = scratch->branches[bi];
        memset(&br, 0, sizeof(br));
        br.type = (RwUInt16)(axis * 4);
        if (task.parent_branch >= 0)
        {
            RpCollBSPBranchNode& p = scratch->branches[task.parent_branch];
            if (task.is_right) { p.rightType = 2; p.rightNode = (RwUInt16)bi; }
            else               { p.leftType  = 2; p.leftNode  = (RwUInt16)bi; }
        }

        // Push right then left so left is visited first; both get branch indices > bi.
        stack[sp].first = task.first + left_cnt;
        stack[sp].count = task.count - left_cnt;
        stack[sp].parent_branch = (int32_t)bi;
        stack[sp].is_right = 1u;
        stack[sp].depth = (uint8_t)(task.depth + 1u);
        ++sp;

        stack[sp].first = task.first;
        stack[sp].count = left_cnt;
        stack[sp].parent_branch = (int32_t)bi;
        stack[sp].is_right = 0u;
        stack[sp].depth = (uint8_t)(task.depth + 1u);
        ++sp;
    }

    RpCollisionData* cd = (RpCollisionData*)alloc_fn(sizeof(RpCollisionData));
    RpCollBSPTree* tree = (RpCollBSPTree*)alloc_fn(sizeof(RpCollBSPTree));
    RpCollBSPLeafNode* leaves = (RpCollBSPLeafNode*)alloc_fn((size_t)nleaf * sizeof(RpCollBSPLeafNode));
    RpCollBSPBranchNode* branches = (nbranch > 0u)
        ? (RpCollBSPBranchNode*)alloc_fn((size_t)nbranch * sizeof(RpCollBSPBranchNode))
        : NULL;

    if (!cd || !tree || !leaves || (nbranch > 0u && !branches))
    {
        if (branches) free_fn(branches);
        if (leaves) free_fn(leaves);
        if (tree) free_fn(tree);
        if (cd) free_fn(cd);
        free_fn(tmap);
        return NULL;
    }

    memset(cd, 0, sizeof(*cd));
    memset(tree, 0, sizeof(*tree));
    memcpy(leaves, scratch->leaves, (size_t)nleaf * sizeof(RpCollBSPLeafNode));
    if (nbranch > 0u)
    {
        memcpy(branches, scratch->branches, (size_t)nbranch * sizeof(RpCollBSPBranchNode));
    }

    tree->numLeafNodes = (RwUInt32)nleaf;
    tree->branchNodes  = branches;
    tree->leafNodes    = leaves;
    cd->tree           = tree;
    cd->triangleMap    = tmap;

    psp_auto_bsp_refit(cd, tris, num_tris, verts, num_verts, scratch);
    return cd;
}

#endif // BFBB_PSP_AUTO_BSP_H
