#ifndef BFBB_PSP_PTANK_LAYOUT_H
#define BFBB_PSP_PTANK_LAYOUT_H

#include <stddef.h>
#include <stdint.h>

// RenderWare RpPTank data flags used for layout selection (matching rpptank.h).
static const uint32_t PSP_PTANK_DFLAG_ARRAY = 0x10000000u;
static const uint32_t PSP_PTANK_DFLAG_STRUCTURE = 0x20000000u;

static const uint32_t PSP_PTANK_CLUSTER_SIZES[9] = {
    12u, // 0: POSITION (RwV3d)
    4u,  // 1: COLOR (RwRGBA)
    8u,  // 2: SIZE (RwV2d)
    64u, // 3: MATRIX (RwMatrix)
    12u, // 4: NORMAL (RwV3d)
    4u,  // 5: 2DROTATE (RwReal)
    16u, // 6: VTXCOLOR (RwRGBA[4])
    16u, // 7: VTX2TEXCOORDS (RwTexCoords[2])
    32u  // 8: VTX4TEXCOORDS (RwTexCoords[4])
};

struct PspPTankClusterPlan
{
    uint32_t offset;
    uint32_t stride;
    uint8_t active;
};

struct PspPTankLayoutPlan
{
    size_t total_bytes;
    uint32_t struct_stride;
    uint8_t is_structure;
    PspPTankClusterPlan clusters[9];
};

// Compute RenderWare-compliant RpPTank memory layout:
// - rpPTANKDFLAGARRAY (without STRUCTURE): separate contiguous arrays per cluster (SoA),
//   used by zParPTank.cpp (sparkles, bubbles, steam).
// - rpPTANKDFLAGSTRUCTURE (or default when neither flag is set): single interleaved
//   array of particle structs (AoS) sharing one stride across all active clusters,
//   required by xPtankPool (ptank_pool__pos_color_size_uv2, ptank_pool__color_mat_uv2).
inline PspPTankLayoutPlan psp_ptank_compute_layout(uint32_t max_particles, uint32_t data_flags)
{
    PspPTankLayoutPlan plan;
    plan.total_bytes = 0u;
    plan.struct_stride = 0u;
    for (int bit = 0; bit < 9; ++bit)
    {
        plan.clusters[bit].offset = 0u;
        plan.clusters[bit].stride = 0u;
        plan.clusters[bit].active = 0u;
    }

    const bool use_array = ((data_flags & PSP_PTANK_DFLAG_ARRAY) != 0u) &&
                           ((data_flags & PSP_PTANK_DFLAG_STRUCTURE) == 0u);
    plan.is_structure = use_array ? 0u : 1u;

    if (max_particles == 0u) return plan;

    if (use_array)
    {
        size_t off = 0u;
        for (int bit = 0; bit < 9; ++bit)
        {
            if (data_flags & (1u << bit))
            {
                const uint32_t csize = PSP_PTANK_CLUSTER_SIZES[bit];
                plan.clusters[bit].offset = (uint32_t)off;
                plan.clusters[bit].stride = csize;
                plan.clusters[bit].active = 1u;
                off += (size_t)max_particles * (size_t)csize;
            }
        }
        plan.total_bytes = off;
    }
    else
    {
        uint32_t stride = 0u;
        for (int bit = 0; bit < 9; ++bit)
        {
            if (data_flags & (1u << bit))
            {
                plan.clusters[bit].offset = stride;
                plan.clusters[bit].active = 1u;
                stride += PSP_PTANK_CLUSTER_SIZES[bit];
            }
        }
        stride = (stride + 3u) & ~3u;
        for (int bit = 0; bit < 9; ++bit)
        {
            if (plan.clusters[bit].active)
            {
                plan.clusters[bit].stride = stride;
            }
        }
        plan.struct_stride = stride;
        plan.total_bytes = (size_t)max_particles * (size_t)stride;
    }
    return plan;
}

#endif
