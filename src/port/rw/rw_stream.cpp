#include "rw_psp_internal.h"
#include "psp_wood_mips.h"
#include "psp_mipmaps.h"
#include "psp_zfight_fix.h"
#include "psp_baked_skin.h"
#include "psp_env_pvs.h"
#include "psp_simp_batch.h"
#include "xString.h"
#include "xstransvc.h"
#include <rpcollbsptree.h>

extern "C" {
#include "platform.h"
}

#include <pspkernel.h>

#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

namespace
{
uint32_t s_stat_txds = 0;
uint32_t s_stat_clumps = 0;
uint32_t s_stat_geoms = 0;
uint32_t s_stat_skins = 0;

const uint32_t kChunkStruct = 0x01;
const uint32_t kChunkString = 0x02;
const uint32_t kChunkExtension = 0x03;
const uint32_t kChunkTexture = 0x06;
const uint32_t kChunkMaterial = 0x07;
const uint32_t kChunkMaterialList = 0x08;
const uint32_t kChunkFrameList = 0x0E;
const uint32_t kChunkGeometry = 0x0F;
const uint32_t kChunkClump = 0x10;
const uint32_t kChunkAtomic = 0x14;
const uint32_t kChunkTextureNative = 0x15;
const uint32_t kChunkTexDictionary = 0x16;
const uint32_t kChunkGeometryList = 0x1A;
const uint32_t kChunkSkin = 0x116;
const uint32_t kChunkCollPlugin = 0x11D;
const uint32_t kChunkHAnim = 0x11E;
const uint32_t kChunkBinMesh = 0x50E;
const uint32_t kChunkPspGuGeom = 0x00505351;
const uint32_t kChunkPspBakedSkin = PSP_BAKED_SKIN_CHUNK;
const uint32_t kPspFourCC = 0x00505350; // "PSP\0"

void set_identity(RwMatrix* m)
{
    if (!m) return;
    memset(m, 0, sizeof(*m));
    m->right.x = 1.0f;
    m->up.y = 1.0f;
    m->at.z = 1.0f;
}

bool stream_read_exact(RwStream* s, void* dst, uint32_t n)
{
    if (!s || s->type != rwSTREAMMEMORY) return false;
    if (s->Type.memory.position + n > s->Type.memory.nSize) return false;
    if (n > 0)
    {
        memcpy(dst, s->Type.memory.memBlock + s->Type.memory.position, n);
        s->Type.memory.position += n;
        s->position = (RwInt32)s->Type.memory.position;
    }
    return true;
}

bool stream_skip(RwStream* s, uint32_t n)
{
    if (!s || s->type != rwSTREAMMEMORY) return false;
    if (s->Type.memory.position + n > s->Type.memory.nSize)
    {
        s->Type.memory.position = s->Type.memory.nSize;
        s->position = (RwInt32)s->Type.memory.position;
        return false;
    }
    s->Type.memory.position += n;
    s->position = (RwInt32)s->Type.memory.position;
    return true;
}

uint32_t stream_pos(const RwStream* s)
{
    return (s && s->type == rwSTREAMMEMORY) ? s->Type.memory.position : 0;
}

void stream_seek(RwStream* s, uint32_t pos)
{
    if (!s || s->type != rwSTREAMMEMORY) return;
    if (pos > s->Type.memory.nSize) pos = s->Type.memory.nSize;
    s->Type.memory.position = pos;
    s->position = (RwInt32)pos;
}

struct ChunkHdr
{
    uint32_t type;
    uint32_t length;
    uint32_t version;
};

bool read_chunk_hdr(RwStream* s, ChunkHdr* out)
{
    return stream_read_exact(s, out, 12);
}

bool read_rw_string(RwStream* s, char* out, size_t out_cap)
{
    ChunkHdr h;
    if (!read_chunk_hdr(s, &h) || h.type != kChunkString) return false;
    uint32_t end_pos = stream_pos(s) + h.length;
    uint32_t to_read = h.length;
    if (to_read >= out_cap) to_read = (uint32_t)(out_cap - 1);
    if (to_read > 0 && !stream_read_exact(s, out, to_read)) return false;
    out[to_read] = '\0';
    stream_seek(s, end_pos);
    return true;
}

static const size_t kTexRegCap = 2048;
static RwTexture* s_tex_registry[kTexRegCap];
static size_t s_tex_reg_count = 0;

void tex_registry_add(RwTexture* tex)
{
    if (!tex) return;
    for (size_t i = 0; i < s_tex_reg_count; ++i)
    {
        if (s_tex_registry[i] == tex) return;
    }
    if (s_tex_reg_count < kTexRegCap)
    {
        s_tex_registry[s_tex_reg_count++] = tex;
    }
}

void tex_registry_remove(RwTexture* tex)
{
    if (!tex) return;
    for (size_t i = 0; i < s_tex_reg_count; ++i)
    {
        if (s_tex_registry[i] == tex)
        {
            s_tex_registry[i] = s_tex_registry[--s_tex_reg_count];
            return;
        }
    }
}

bool tex_registry_contains(const RwTexture* tex)
{
    if (!tex) return false;
    for (size_t i = 0; i < s_tex_reg_count; ++i)
    {
        if (s_tex_registry[i] == tex) return true;
    }
    return false;
}

RwTexture* lookup_scene_texture(const char* name)
{
    if (!name || !name[0]) return NULL;

    // 1. Try "<name>.RW3" first (BFBB RWTX asset naming) and verify it is a real RwTexture
    char with_ext[64];
    size_t len = strlen(name);
    if (len + 4 < sizeof(with_ext))
    {
        memcpy(with_ext, name, len);
        memcpy(with_ext + len, ".RW3", 5);
        RwTexture* tex = (RwTexture*)xSTFindAsset(xStrHash(with_ext), NULL);
        if (tex_registry_contains(tex))
        {
            return tex;
        }
    }

    // 2. Try exact name hash (verified against loaded RwTexture registry)
    RwTexture* tex = (RwTexture*)xSTFindAsset(xStrHash(name), NULL);
    if (tex_registry_contains(tex))
    {
        return tex;
    }

    // 3. Fallback: case-insensitive scan of loaded RwTexture names
    for (size_t i = 0; i < s_tex_reg_count; ++i)
    {
        if (s_tex_registry[i] && strcasecmp(s_tex_registry[i]->name, name) == 0)
        {
            return s_tex_registry[i];
        }
    }
    return NULL;
}

__attribute__((optimize("Os")))
RpMaterial* read_material_chunk(RwStream* s, uint32_t mat_end)
{
    PspMaterialWrap* mw = (PspMaterialWrap*)RwCalloc(1, sizeof(PspMaterialWrap));
    if (!mw) return NULL;
    mw->mat.refCount = 1;
    mw->mat.color.red = 255;
    mw->mat.color.green = 255;
    mw->mat.color.blue = 255;
    mw->mat.color.alpha = 255;
    mw->mat.surfaceProps.ambient = 1.0f;
    mw->mat.surfaceProps.specular = 0.0f;
    mw->mat.surfaceProps.diffuse = 1.0f;

    ChunkHdr h;
    while (stream_pos(s) + 12 <= mat_end)
    {
        if (!read_chunk_hdr(s, &h)) break;
        uint32_t next_pos = stream_pos(s) + h.length;
        if (next_pos > mat_end) break;

        if (h.type == kChunkStruct && h.length >= 28)
        {
            uint32_t flags = 0;
            RwRGBA col;
            uint32_t unused = 0, is_textured = 0;
            RwSurfaceProperties sp;
            stream_read_exact(s, &flags, 4);
            stream_read_exact(s, &col, 4);
            stream_read_exact(s, &unused, 4);
            stream_read_exact(s, &is_textured, 4);
            stream_read_exact(s, &sp, 12);
            mw->mat.color = col;
            mw->mat.surfaceProps = sp;
        }
        else if (h.type == kChunkTexture)
        {
            ChunkHdr th;
            if (read_chunk_hdr(s, &th) && th.type == kChunkStruct)
            {
                stream_skip(s, th.length);
                char tname[64] = "";
                char mname[64] = "";
                read_rw_string(s, tname, sizeof(tname));
                read_rw_string(s, mname, sizeof(mname));
                mw->mat.texture = lookup_scene_texture(tname);
            }
        }
        stream_seek(s, next_pos);
    }
    return &mw->mat;
}

void read_material_list(RwStream* s, uint32_t end_pos, RpMaterialList* ml)
{
    ChunkHdr h;
    if (!read_chunk_hdr(s, &h) || h.type != kChunkStruct || h.length < 4)
    {
        stream_seek(s, end_pos);
        return;
    }
    uint32_t struct_end = stream_pos(s) + h.length;
    uint32_t count = 0;
    stream_read_exact(s, &count, 4);
    if (count > 4096) count = 0;

    int32_t* refs = NULL;
    if (count > 0)
    {
        refs = (int32_t*)RwCalloc(count, sizeof(int32_t));
        if (refs) stream_read_exact(s, refs, count * 4);
        ml->materials = (RpMaterial**)RwCalloc(count, sizeof(RpMaterial*));
        ml->numMaterials = (RwInt32)count;
        ml->space = (RwInt32)count;
    }
    stream_seek(s, struct_end);

    for (uint32_t i = 0; i < count; ++i)
    {
        int32_t r = refs ? refs[i] : -1;
        if (r >= 0 && (uint32_t)r < i && ml->materials)
        {
            ml->materials[i] = ml->materials[r];
            if (ml->materials[i]) ml->materials[i]->refCount++;
        }
        else
        {
            ChunkHdr mh;
            if (stream_pos(s) + 12 <= end_pos && read_chunk_hdr(s, &mh) && mh.type == kChunkMaterial)
            {
                uint32_t mend = stream_pos(s) + mh.length;
                if (ml->materials) ml->materials[i] = read_material_chunk(s, mend);
                stream_seek(s, mend);
            }
        }
    }
    if (refs) RwFree(refs);
    stream_seek(s, end_pos);
}

__attribute__((noinline, optimize("Os")))
RpGeometry* read_geometry_chunk(RwStream* s, uint32_t geom_end, bool clump_has_hanim = false)
{
    PspGeometryWrap* gw = (PspGeometryWrap*)RwCalloc(1, sizeof(PspGeometryWrap));
    if (!gw) return NULL;
    RpGeometry* g = &gw->geom;
    g->refCount = 1;

    ChunkHdr h;
    while (stream_pos(s) + 12 <= geom_end)
    {
        if (!read_chunk_hdr(s, &h)) break;
        uint32_t next_pos = stream_pos(s) + h.length;
        if (next_pos > geom_end) break;

        if (h.type == kChunkStruct && h.length >= 16)
        {
            uint32_t flags = 0, numTris = 0, numVerts = 0, numMorphs = 0;
            stream_read_exact(s, &flags, 4);
            stream_read_exact(s, &numTris, 4);
            stream_read_exact(s, &numVerts, 4);
            stream_read_exact(s, &numMorphs, 4);

            g->flags = flags;
            g->numTriangles = (RwInt32)numTris;
            g->numVertices = (RwInt32)numVerts;
            g->numMorphTargets = (RwInt32)(numMorphs ? numMorphs : 1);

            if (!(flags & rpGEOMETRYNATIVE))
            {
                if ((flags & rpGEOMETRYPRELIT) && numVerts > 0)
                {
                    g->preLitLum = (RwRGBA*)RwCalloc(numVerts, sizeof(RwRGBA));
                    if (g->preLitLum) stream_read_exact(s, g->preLitLum, numVerts * sizeof(RwRGBA));
                }

                uint32_t uv_sets = (flags >> 16) & 0xFF;
                if (uv_sets == 0 && (flags & rpGEOMETRYTEXTURED2)) uv_sets = 2;
                else if (uv_sets == 0 && (flags & rpGEOMETRYTEXTURED)) uv_sets = 1;
                if (uv_sets > 8) uv_sets = 8;
                g->numTexCoordSets = (RwInt32)uv_sets;

                for (uint32_t t = 0; t < uv_sets; ++t)
                {
                    if (numVerts > 0)
                    {
                        g->texCoords[t] = (RwTexCoords*)RwCalloc(numVerts, sizeof(RwTexCoords));
                        if (g->texCoords[t])
                        {
                            stream_read_exact(s, g->texCoords[t], numVerts * sizeof(RwTexCoords));
                        }
                    }
                }

                if (numTris > 0)
                {
                    g->triangles = (RpTriangle*)RwCalloc(numTris, sizeof(RpTriangle));
                    if (g->triangles)
                    {
                        for (uint32_t ti = 0; ti < numTris; ++ti)
                        {
                            uint16_t raw[4];
                            stream_read_exact(s, raw, 8);
                            // RW stream order: v2, v1, matId, v3
                            g->triangles[ti].vertIndex[0] = raw[1];
                            g->triangles[ti].vertIndex[1] = raw[0];
                            g->triangles[ti].vertIndex[2] = raw[3];
                            g->triangles[ti].matIndex = (RwInt16)raw[2];
                        }
                    }
                }

                g->morphTarget = (RpMorphTarget*)RwCalloc((size_t)g->numMorphTargets, sizeof(RpMorphTarget));
                if (g->morphTarget)
                {
                    for (RwInt32 mi = 0; mi < g->numMorphTargets; ++mi)
                    {
                        RpMorphTarget* mt = &g->morphTarget[mi];
                        mt->parentGeom = g;
                        uint32_t hasVerts = 0, hasNorms = 0;
                        stream_read_exact(s, &mt->boundingSphere, sizeof(RwSphere));
                        stream_read_exact(s, &hasVerts, 4);
                        stream_read_exact(s, &hasNorms, 4);
                        if (hasVerts && numVerts > 0)
                        {
                            mt->verts = (RwV3d*)RwCalloc(numVerts, sizeof(RwV3d));
                            if (mt->verts) stream_read_exact(s, mt->verts, numVerts * sizeof(RwV3d));
                        }
                        if (hasNorms && numVerts > 0)
                        {
                            mt->normals = (RwV3d*)RwCalloc(numVerts, sizeof(RwV3d));
                            if (mt->normals) stream_read_exact(s, mt->normals, numVerts * sizeof(RwV3d));
                        }
                    }
                }
            }
        }
        else if (h.type == kChunkMaterialList)
        {
            read_material_list(s, next_pos, &g->matList);
        }
        else if (h.type == kChunkExtension)
        {
            ChunkHdr eh;
            while (stream_pos(s) + 12 <= next_pos)
            {
                if (!read_chunk_hdr(s, &eh)) break;
                uint32_t e_end = stream_pos(s) + eh.length;
                if (e_end > next_pos) break;

                if (eh.type == kChunkBinMesh && eh.length >= 12)
                {
                    uint32_t bm_flags = 0, bm_meshes = 0, bm_total = 0;
                    stream_read_exact(s, &bm_flags, 4);
                    stream_read_exact(s, &bm_meshes, 4);
                    stream_read_exact(s, &bm_total, 4);

                    size_t hdr_bytes = sizeof(RpMeshHeader) + (size_t)bm_meshes * sizeof(RpMesh);
                    size_t idx_bytes = (size_t)bm_total * sizeof(RxVertexIndex);
                    uint8_t* block = (uint8_t*)RwCalloc(1, hdr_bytes + idx_bytes);
                    if (block)
                    {
                        RpMeshHeader* mh = (RpMeshHeader*)block;
                        mh->flags = bm_flags;
                        mh->numMeshes = (RwUInt16)bm_meshes;
                        mh->totalIndicesInMesh = bm_total;
                        mh->firstMeshOffset = 0;
                        RpMesh* meshes = (RpMesh*)(mh + 1);
                        RxVertexIndex* idx_cursor = (RxVertexIndex*)(block + hdr_bytes);
                        uint32_t idx_rem = bm_total;

                        for (uint32_t mi = 0; mi < bm_meshes; ++mi)
                        {
                            uint32_t cnt = 0, mat_idx = 0;
                            if (!stream_read_exact(s, &cnt, 4) || !stream_read_exact(s, &mat_idx, 4)) break;
                            const uint32_t cur_pos = stream_pos(s);
                            const uint32_t max_stream = (cur_pos <= e_end) ? ((e_end - cur_pos) / 4u) : 0u;
                            uint32_t step = (cnt <= idx_rem) ? cnt : idx_rem;
                            meshes[mi].indices = idx_cursor;
                            meshes[mi].material = (g->matList.materials && mat_idx < (uint32_t)g->matList.numMaterials)
                                                      ? g->matList.materials[mat_idx]
                                                      : NULL;
                            if (cnt <= max_stream)
                            {
                                meshes[mi].numIndices = step;
                                for (uint32_t k = 0; k < cnt; ++k)
                                {
                                    uint32_t v32 = 0;
                                    if (!stream_read_exact(s, &v32, 4))
                                    {
                                        meshes[mi].numIndices = (k < step) ? k : step;
                                        step = meshes[mi].numIndices;
                                        break;
                                    }
                                    if (k < idx_rem) idx_cursor[k] = (RxVertexIndex)v32;
                                }
                                idx_cursor += step;
                                idx_rem -= step;
                            }
                            else
                            {
                                meshes[mi].numIndices = 0;
                                break;
                            }
                        }
                        g->mesh = mh;
                    }
                }
                else if (eh.type == kChunkSkin && eh.length >= 4 && !(g->flags & rpGEOMETRYNATIVE) && !gw->skin)
                {
                    uint8_t sh[4] = { 0, 0, 0, 0 };
                    stream_read_exact(s, sh, 4);
                    uint32_t numBones = sh[0];
                    uint32_t numUsed = sh[1];
                    if (numUsed > 0) stream_skip(s, numUsed);

                    RpSkin* skin = (RpSkin*)RwCalloc(1, sizeof(RpSkin));
                    if (skin)
                    {
                        skin->numBones = numBones;
                        skin->numVertices = (RwUInt32)g->numVertices;
                        if (g->numVertices > 0)
                        {
                            skin->vertexBoneIndices = (RwUInt32*)RwCalloc((size_t)g->numVertices, sizeof(RwUInt32));
                            skin->vertexBoneWeights = (RwMatrixWeights*)RwCalloc((size_t)g->numVertices, sizeof(RwMatrixWeights));
                            if (skin->vertexBoneIndices)
                            {
                                stream_read_exact(s, skin->vertexBoneIndices, (uint32_t)g->numVertices * 4);
                            }
                            if (skin->vertexBoneWeights)
                            {
                                stream_read_exact(s, skin->vertexBoneWeights, (uint32_t)g->numVertices * 16);
                            }
                        }
                        if (numBones > 0)
                        {
                            skin->skinToBoneMatrices = (RwMatrix*)RwCalloc(numBones, sizeof(RwMatrix));
                            if (skin->skinToBoneMatrices)
                            {
                                stream_read_exact(s, skin->skinToBoneMatrices, numBones * 64);
                            }
                        }
                        gw->skin = skin;
                        ++s_stat_skins;
                    }
                }
                else if (eh.type == kChunkCollPlugin && eh.length >= 8 && !gw->coll_data)
                {
                    uint32_t numLeafNodes = 0, numTriangles = 0;
                    if (stream_read_exact(s, &numLeafNodes, 4) &&
                        stream_read_exact(s, &numTriangles, 4) &&
                        numLeafNodes > 0 && numLeafNodes <= 65535u &&
                        numTriangles > 0 && numTriangles <= 65535u &&
                        numTriangles == (uint32_t)g->numTriangles)
                    {
                        uint32_t numBranchNodes = numLeafNodes - 1u;
                        uint32_t need = 8u + numBranchNodes * 16u + numLeafNodes * 4u + numTriangles * 4u;
                        if (need <= eh.length)
                        {
                            RpCollisionData* cd = (RpCollisionData*)RwCalloc(1, sizeof(RpCollisionData));
                            RpCollBSPTree* tree = (RpCollBSPTree*)RwCalloc(1, sizeof(RpCollBSPTree));
                            RpCollBSPBranchNode* branches = numBranchNodes
                                ? (RpCollBSPBranchNode*)RwMalloc((size_t)numBranchNodes * sizeof(RpCollBSPBranchNode))
                                : NULL;
                            RpCollBSPLeafNode* leaves =
                                (RpCollBSPLeafNode*)RwMalloc((size_t)numLeafNodes * sizeof(RpCollBSPLeafNode));
                            RwUInt16* tmap = (RwUInt16*)RwMalloc((size_t)numTriangles * sizeof(RwUInt16));
                            bool ok = (cd && tree && leaves && tmap && (numBranchNodes == 0 || branches != NULL));
                            if (ok)
                            {
                                for (uint32_t i = 0; i < numBranchNodes; ++i)
                                {
                                    uint8_t raw_b[16];
                                    if (!stream_read_exact(s, raw_b, 16)) { ok = false; break; }
                                    RpCollBSPBranchNode& b = branches[i];
                                    b.rightType = raw_b[0];
                                    b.leftType = raw_b[1];
                                    memcpy(&b.type, raw_b + 2, 2);
                                    memcpy(&b.rightNode, raw_b + 4, 2);
                                    memcpy(&b.leftNode, raw_b + 6, 2);
                                    memcpy(&b.leftValue, raw_b + 8, 4);
                                    memcpy(&b.rightValue, raw_b + 12, 4);
                                    if ((b.type != 0 && b.type != 4 && b.type != 8) ||
                                        (b.leftType != 1 && b.leftType != 2) ||
                                        (b.rightType != 1 && b.rightType != 2) ||
                                        (b.leftType == 1 ? b.leftNode >= numLeafNodes : b.leftNode >= numBranchNodes) ||
                                        (b.rightType == 1 ? b.rightNode >= numLeafNodes : b.rightNode >= numBranchNodes))
                                    {
                                        ok = false;
                                        break;
                                    }
                                }
                            }
                            if (ok)
                            {
                                for (uint32_t i = 0; i < numLeafNodes; ++i)
                                {
                                    uint16_t raw_l[2];
                                    if (!stream_read_exact(s, raw_l, 4)) { ok = false; break; }
                                    leaves[i].firstPolygon = raw_l[0];
                                    leaves[i].numPolygons = raw_l[1];
                                    if ((uint32_t)raw_l[0] + (uint32_t)raw_l[1] > numTriangles)
                                    {
                                        ok = false;
                                        break;
                                    }
                                }
                            }
                            if (ok)
                            {
                                for (uint32_t i = 0; i < numTriangles; ++i)
                                {
                                    uint32_t tri_idx = 0;
                                    if (!stream_read_exact(s, &tri_idx, 4) || tri_idx >= (uint32_t)g->numTriangles)
                                    {
                                        ok = false;
                                        break;
                                    }
                                    tmap[i] = (RwUInt16)tri_idx;
                                }
                            }
                            if (ok)
                            {
                                tree->numLeafNodes = numLeafNodes;
                                tree->branchNodes = branches;
                                tree->leafNodes = leaves;
                                cd->flags = 0;
                                cd->tree = tree;
                                cd->numTriangles = (RwInt32)numTriangles;
                                cd->triangleMap = tmap;
                                gw->coll_data = cd;
                            }
                            else
                            {
                                if (tmap) RwFree(tmap);
                                if (leaves) RwFree(leaves);
                                if (branches) RwFree(branches);
                                if (tree) RwFree(tree);
                                if (cd) RwFree(cd);
                            }
                        }
                    }
                }
                else if (eh.type == kChunkPspGuGeom && eh.length >= 16)
                {
                    // Skinned clumps with RpHAnim always render via render_skinned_atomic and
                    // never read gw->psp_gu_data; skip allocating/flushing legacy PSP1 blobs.
                    if (!(clump_has_hanim && gw->skin))
                    {
                        void* gubuf = RwMalloc(eh.length);
                        if (gubuf && stream_read_exact(s, gubuf, eh.length) &&
                            psp_gu_geometry_valid(gubuf, eh.length))
                        {
                            bool has_dup_sign_tex = false;
                            if (g->matList.materials && g->matList.numMaterials > 0)
                            {
                                for (RwInt32 mi = 0; mi < g->matList.numMaterials; ++mi)
                                {
                                    const RpMaterial* m = g->matList.materials[mi];
                                    if (m && m->texture && psp_is_duplicate_face_sign_texture(m->texture->name))
                                    {
                                        has_dup_sign_tex = true;
                                        break;
                                    }
                                }
                            }
                            if (has_dup_sign_tex)
                            {
                                psp_fix_shadowed_coplanar_sign_faces((PspGuGeomData*)gubuf, eh.length);
                            }
                            sceKernelDcacheWritebackRange(gubuf, eh.length);
                            gw->psp_gu_data = (PspGuGeomData*)gubuf;
                            gw->psp_gu_size = eh.length;
                        }
                        else if (gubuf)
                        {
                            RwFree(gubuf);
                        }
                    }
                }
                else if (eh.type == kChunkPspBakedSkin && eh.length >= sizeof(PspBakedSkinHeader) &&
                         eh.length <= 768u * 1024u && !gw->psp_baked_skin)
                {
                    void* skbuf = RwMalloc(eh.length);
                    if (skbuf && stream_read_exact(s, skbuf, eh.length))
                    {
                        gw->psp_baked_skin = skbuf;
                        gw->psp_baked_skin_size = eh.length;
                    }
                    else if (skbuf)
                    {
                        RwFree(skbuf);
                    }
                }

                stream_seek(s, e_end);
            }
        }

        stream_seek(s, next_pos);
    }

    if (clump_has_hanim && gw->skin && gw->psp_gu_data)
    {
        RwFree(gw->psp_gu_data);
        gw->psp_gu_data = NULL;
        gw->psp_gu_size = 0;
    }

    if (g->matList.materials && g->matList.numMaterials > 0)
    {
        for (RwInt32 mi = 0; mi < g->matList.numMaterials; ++mi)
        {
            const RpMaterial* m = g->matList.materials[mi];
            if (m && m->texture)
            {
                const RwRaster* r = m->texture->raster;
                const bool by_flag = (r != NULL) &&
                    ((((const PspRasterWrap*)r)->depth_bias_flags & PSP_DEPTH_BIAS_FROZEN_2PASS) != 0u);
                const bool by_name =
                    strcmp(m->texture->name, "b2_SW_frozen") == 0 ||
                    strcmp(m->texture->name, "b2_SB_frozen") == 0;
                if (by_flag || by_name)
                {
                    gw->frozen_2pass = 1u;
                    break;
                }
            }
        }
    }

    if (gw->psp_baked_skin)
    {
        if (gw->skin && g->matList.numMaterials > 0 &&
            psp_baked_skin_valid(gw->psp_baked_skin, gw->psp_baked_skin_size,
                                 (uint32_t)gw->skin->numBones, (uint32_t)g->numVertices,
                                 (uint32_t)g->matList.numMaterials))
        {
            sceKernelDcacheWritebackRange(gw->psp_baked_skin, gw->psp_baked_skin_size);
        }
        else
        {
            RwFree(gw->psp_baked_skin);
            gw->psp_baked_skin = NULL;
            gw->psp_baked_skin_size = 0;
        }
    }

    if (g->morphTarget && g->morphTarget[0].verts)
    {
        gw->coll_rest_verts = g->morphTarget[0].verts;
    }

    if (gw->skin && !gw->skin_cache_ready && !(g->flags & rpGEOMETRYNATIVE))
    {
        psp_gu_prewarm_skin_cache(gw);
    }

    ++s_stat_geoms;
    return g;
}

void destroy_geometry_internal(RpGeometry* g)
{
    if (!g) return;
    if (--g->refCount > 0) return;
    PspGeometryWrap* gw = (PspGeometryWrap*)g;
    psp_gu_geometry_release_tint(g);
    if (!gw->skin_cache_from_baked)
    {
        if (gw->skin_baked_colors) RwFree(gw->skin_baked_colors);
        if (gw->skin_hw_batch_verts) RwFree(gw->skin_hw_batch_verts);
        if (gw->skin_hw_batches) RwFree(gw->skin_hw_batches);
        if (gw->skin_inv_binds_psp) RwFree(gw->skin_inv_binds_psp);
        if (gw->skin_bone_bounds) RwFree(gw->skin_bone_bounds);
    }
    if (gw->psp_baked_skin) RwFree(gw->psp_baked_skin);
    if (gw->skin_mat_indices) RwFree(gw->skin_mat_indices);
    if (gw->skin_mat_offsets) RwFree(gw->skin_mat_offsets);
    if (gw->skin_mat_counts) RwFree(gw->skin_mat_counts);
    if (gw->skin_hw_verts) RwFree(gw->skin_hw_verts);
    if (gw->skin_rigid_verts) RwFree(gw->skin_rigid_verts);
    if (gw->skin_blend_verts) RwFree(gw->skin_blend_verts);
    if (gw->skin_bone_starts) RwFree(gw->skin_bone_starts);
    if (gw->skin_split_batches) RwFree(gw->skin_split_batches);
    if (gw->skin_split_indices) RwFree(gw->skin_split_indices);
    if (gw->skin)
    {
        if (gw->skin->vertexBoneIndices) RwFree(gw->skin->vertexBoneIndices);
        if (gw->skin->vertexBoneWeights) RwFree(gw->skin->vertexBoneWeights);
        if (gw->skin->skinToBoneMatrices) RwFree(gw->skin->skinToBoneMatrices);
        RwFree(gw->skin);
    }
    if (gw->coll_data)
    {
        if (gw->coll_data->tree)
        {
            if (gw->coll_data->tree->branchNodes) RwFree(gw->coll_data->tree->branchNodes);
            if (gw->coll_data->tree->leafNodes) RwFree(gw->coll_data->tree->leafNodes);
            RwFree(gw->coll_data->tree);
        }
        if (gw->coll_data->triangleMap) RwFree(gw->coll_data->triangleMap);
        RwFree(gw->coll_data);
    }
    if (gw->psp_gu_chunks)
    {
        if (gw->psp_gu_chunks->mesh_chunk_offset) RwFree(gw->psp_gu_chunks->mesh_chunk_offset);
        if (gw->psp_gu_chunks->mesh_chunk_count) RwFree(gw->psp_gu_chunks->mesh_chunk_count);
        if (gw->psp_gu_chunks->mesh_super_offset) RwFree(gw->psp_gu_chunks->mesh_super_offset);
        if (gw->psp_gu_chunks->mesh_super_count) RwFree(gw->psp_gu_chunks->mesh_super_count);
        if (gw->psp_gu_chunks->chunks) RwFree(gw->psp_gu_chunks->chunks);
        if (gw->psp_gu_chunks->supers) RwFree(gw->psp_gu_chunks->supers);
        if (gw->psp_gu_chunks->meshes) RwFree(gw->psp_gu_chunks->meshes);
        RwFree(gw->psp_gu_chunks);
    }
    if (gw->psp_gu_data) RwFree(gw->psp_gu_data);
    if (g->mesh) RwFree(g->mesh);
    if (g->preLitLum) RwFree(g->preLitLum);
    for (int i = 0; i < 8; ++i)
    {
        if (g->texCoords[i]) RwFree(g->texCoords[i]);
    }
    if (g->triangles) RwFree(g->triangles);
    if (g->morphTarget)
    {
        for (RwInt32 i = 0; i < g->numMorphTargets; ++i)
        {
            if (g->morphTarget[i].verts) RwFree(g->morphTarget[i].verts);
            if (g->morphTarget[i].normals) RwFree(g->morphTarget[i].normals);
        }
        RwFree(g->morphTarget);
    }
    if (g->matList.materials)
    {
        for (RwInt32 i = 0; i < g->matList.numMaterials; ++i)
        {
            RpMaterial* m = g->matList.materials[i];
            if (m && --m->refCount <= 0)
            {
                RwFree(m);
            }
        }
        RwFree(g->matList.materials);
    }
    RwFree(gw);
}

void destroy_frame_internal(RwFrame* f)
{
    if (!f) return;
    PspFrameWrap* fw = (PspFrameWrap*)f;
    if (fw->hierarchy)
    {
        RpHAnimHierarchyDestroy(fw->hierarchy);
        fw->hierarchy = NULL;
    }
    RwFree(fw);
}

} // namespace

extern "C" {

void psp_rw_reset_loader_stats(void)
{
    s_stat_txds = 0;
    s_stat_clumps = 0;
    s_stat_geoms = 0;
    s_stat_skins = 0;
    s_tex_reg_count = 0;
}

void psp_rw_get_loader_stats(uint32_t* out_txds, uint32_t* out_clumps,
                             uint32_t* out_geoms, uint32_t* out_skins)
{
    if (out_txds) *out_txds = s_stat_txds;
    if (out_clumps) *out_clumps = s_stat_clumps;
    if (out_geoms) *out_geoms = s_stat_geoms;
    if (out_skins) *out_skins = s_stat_skins;
}

RwTexture* psp_rw_lookup_texture_by_name(const char* name)
{
    return lookup_scene_texture(name);
}

// ============================================================================
// RwStream (memory stream + chunk framing)
// ============================================================================
RwStream* RwStreamOpen(RwStreamType type, RwStreamAccessType accessType, const void* pData)
{
    if (type != rwSTREAMMEMORY || accessType != rwSTREAMREAD || !pData)
    {
        return NULL;
    }
    const RwMemory* mem = (const RwMemory*)pData;
    if (!mem->start || mem->length == 0)
    {
        return NULL;
    }
    RwStream* s = (RwStream*)RwCalloc(1, sizeof(RwStream));
    if (!s) return NULL;
    s->type = rwSTREAMMEMORY;
    s->accessType = rwSTREAMREAD;
    s->position = 0;
    s->Type.memory.memBlock = mem->start;
    s->Type.memory.nSize = mem->length;
    s->Type.memory.position = 0;
    s->rwOwned = TRUE;
    return s;
}

RwBool RwStreamClose(RwStream* stream, void*)
{
    if (stream) RwFree(stream);
    return TRUE;
}

RwBool RwStreamFindChunk(RwStream* stream, RwUInt32 type, RwUInt32* lengthOut, RwUInt32* versionOut)
{
    if (!stream || stream->type != rwSTREAMMEMORY) return FALSE;
    ChunkHdr h;
    while (stream->Type.memory.position + 12 <= stream->Type.memory.nSize)
    {
        if (!read_chunk_hdr(stream, &h)) return FALSE;
        if (h.type == type)
        {
            if (lengthOut) *lengthOut = h.length;
            if (versionOut) *versionOut = h.version;
            return TRUE;
        }
        if (!stream_skip(stream, h.length)) return FALSE;
    }
    return FALSE;
}

RwStream* RwStreamReadChunkHeaderInfo(RwStream* stream, RwChunkHeaderInfo* chunkHeaderInfo)
{
    if (!stream) return NULL;
    ChunkHdr h;
    if (!read_chunk_hdr(stream, &h))
    {
        if (chunkHeaderInfo) memset(chunkHeaderInfo, 0, sizeof(*chunkHeaderInfo));
        return NULL;
    }
    if (chunkHeaderInfo)
    {
        chunkHeaderInfo->type = h.type;
        chunkHeaderInfo->length = h.length;
        chunkHeaderInfo->version = h.version;
        chunkHeaderInfo->buildNum = 0;
        chunkHeaderInfo->isComplex = FALSE;
    }
    return stream;
}

// ============================================================================
// RwFrame + RpHAnim
// ============================================================================
RwFrame* RwFrameCreate(void)
{
    PspFrameWrap* fw = (PspFrameWrap*)RwCalloc(1, sizeof(PspFrameWrap));
    if (fw)
    {
        set_identity(&fw->frame.modelling);
        set_identity(&fw->frame.ltm);
        fw->frame.root = &fw->frame;
        rwLinkListInitialize(&fw->frame.objectList);
    }
    return fw ? &fw->frame : NULL;
}

RwBool RwFrameDestroy(RwFrame* frame)
{
    destroy_frame_internal(frame);
    return TRUE;
}

RwFrame* RwFrameGetRoot(const RwFrame* frame)
{
    if (!frame) return NULL;
    const RwFrame* cur = frame;
    while (cur->object.parent)
    {
        cur = (const RwFrame*)cur->object.parent;
    }
    return (RwFrame*)cur;
}

RwFrame* RwFrameForAllChildren(RwFrame* frame, RwFrameCallBack callBack, void* data)
{
    if (!frame || !callBack) return frame;
    RwFrame* child = frame->child;
    while (child)
    {
        RwFrame* next = child->next;
        if (!callBack(child, data)) return frame;
        child = next;
    }
    return frame;
}

RwBool RwFrameDestroyHierarchy(RwFrame* frame)
{
    if (!frame) return TRUE;
    RwFrame* child = frame->child;
    while (child)
    {
        RwFrame* next = child->next;
        RwFrameDestroyHierarchy(child);
        child = next;
    }
    destroy_frame_internal(frame);
    return TRUE;
}

RpHAnimHierarchy* RpHAnimHierarchyCreate(RwInt32 numNodes, RwUInt32* nodeFlags,
                                         RwInt32* nodeIDs, RpHAnimHierarchyFlag flags,
                                         RwInt32)
{
    RpHAnimHierarchy* h = (RpHAnimHierarchy*)RwCalloc(1, sizeof(RpHAnimHierarchy));
    if (!h) return NULL;
    h->flags = (RwInt32)flags;
    h->numNodes = numNodes;
    if (numNodes > 0)
    {
        h->pNodeInfo = (RpHAnimNodeInfo*)RwCalloc((size_t)numNodes, sizeof(RpHAnimNodeInfo));
        h->pMatrixArray = (RwMatrix*)RwCalloc((size_t)numNodes, sizeof(RwMatrix));
        h->pMatrixArrayUnaligned = h->pMatrixArray;
        for (RwInt32 i = 0; i < numNodes; ++i)
        {
            if (h->pNodeInfo)
            {
                h->pNodeInfo[i].nodeID = nodeIDs ? nodeIDs[i] : i;
                h->pNodeInfo[i].nodeIndex = i;
                h->pNodeInfo[i].flags = nodeFlags ? (RwInt32)nodeFlags[i] : 0;
            }
            if (h->pMatrixArray) set_identity(&h->pMatrixArray[i]);
        }
    }
    return h;
}

RpHAnimHierarchy* RpHAnimHierarchyDestroy(RpHAnimHierarchy* hierarchy)
{
    if (!hierarchy) return NULL;
    psp_gu_on_hierarchy_destroy(hierarchy);
    if (hierarchy->pNodeInfo) RwFree(hierarchy->pNodeInfo);
    if (hierarchy->pMatrixArrayUnaligned) RwFree(hierarchy->pMatrixArrayUnaligned);
    RwFree(hierarchy);
    return NULL;
}

RwBool RpHAnimFrameSetHierarchy(RwFrame* frame, RpHAnimHierarchy* hierarchy)
{
    if (!frame) return FALSE;
    PspFrameWrap* fw = (PspFrameWrap*)frame;
    fw->hierarchy = hierarchy;
    if (hierarchy) hierarchy->parentFrame = frame;
    return TRUE;
}

RpHAnimHierarchy* RpHAnimFrameGetHierarchy(RwFrame* frame)
{
    if (!frame) return NULL;
    return ((PspFrameWrap*)frame)->hierarchy;
}

// ============================================================================
// RwTexDictionary / RwTexture / RwRaster (PSP\0 swizzled loader)
// ============================================================================
static bool raster_has_alpha(const PspRasterWrap* rw)
{
    const RwRaster& r = rw->raster;
    if (!r.cpPixels || r.width <= 0 || r.height <= 0) return false;
    const uint32_t count = (uint32_t)r.width * (uint32_t)r.height;
    // Swizzling permutes pixels, so opacity can be inspected without unswizzling.
    if ((rw->gu_psm == 4 || rw->gu_psm == 5) && r.palette)
    {
        const uint32_t need = (rw->gu_psm == 4) ? ((count + 1u) >> 1) : count;
        if (rw->pixel_bytes < need || rw->clut_count == 0u) return false;
        for (uint32_t i = 0; i < count; ++i)
        {
            uint32_t index = rw->gu_psm == 4 ?
                (r.cpPixels[i >> 1] >> ((i & 1u) * 4u)) & 15u : r.cpPixels[i];
            if (index < rw->clut_count && r.palette[index * 4u + 3u] < 252u) return true;
        }
    }
    else if (rw->gu_psm == 2)
    {
        if (rw->pixel_bytes < count * 2u) return false;
        const uint16_t* pixels = (const uint16_t*)r.cpPixels;
        for (uint32_t i = 0; i < count; ++i)
            if ((pixels[i] & 0xF000u) != 0xF000u) return true;
    }
    else if (rw->gu_psm == 3)
    {
        if (rw->pixel_bytes < count * 4u) return false;
        for (uint32_t i = 0; i < count; ++i)
            if (r.cpPixels[i * 4u + 3u] < 252u) return true;
    }
    return false;
}

RwRaster* RwRasterCreate(RwInt32 width, RwInt32 height, RwInt32 depth, RwInt32 flags)
{
    PspRasterWrap* rw = (PspRasterWrap*)RwCalloc(1, sizeof(PspRasterWrap));
    if (!rw) return NULL;
    rw->raster.parent = &rw->raster;
    rw->raster.width = width;
    rw->raster.height = height;
    rw->raster.depth = depth;
    rw->raster.cType = (RwUInt8)(flags & rwRASTERTYPEMASK);
    rw->raster.cFlags = (RwUInt8)(flags & 0xFF);
    rw->raster.cFormat = (RwUInt8)((flags >> 8) & 0xFF);
    rw->raster.originalWidth = width;
    rw->raster.originalHeight = height;
    rw->clear_color = 0xFF000000u;
    return &rw->raster;
}

int psp_rw_camera_texture_prepare(RwRaster* raster)
{
    if (!raster || raster->cType != rwRASTERTYPECAMERATEXTURE ||
        (raster->cFlags & rwRASTERDONTALLOCATE)) return 0;
    const int width = raster->width, height = raster->height;
    if (width <= 0 || height <= 0 || width > 256 || height > 256 ||
        (width & (width - 1)) != 0 || (height & (height - 1)) != 0) return 0;
    PspRasterWrap* rw = (PspRasterWrap*)raster;
    if (!rw->owned_blob)
    {
        // GE renders the monitor in RGB565; keep an uncached-by-VRAM linear copy
        // for sampling after the shared EDRAM render target is reused.
        rw->pixel_bytes = (uint32_t)width * (uint32_t)height * 2u;
        // Include the complete final cache line, also for tiny 1/2/4px RTTs.
        // GE handoff may invalidate padding, never a neighbouring allocation.
        rw->owned_blob = RwCalloc(1, ((rw->pixel_bytes + 63u) & ~63u) + 63u);
        if (!rw->owned_blob) return 0;
        // Isolate GE's DMA destination on whole cache lines: invalidation after
        // the copy must never discard dirty bytes from a neighbouring allocation.
        rw->raster.cpPixels = (RwUInt8*)(((uintptr_t)rw->owned_blob + 63u) & ~(uintptr_t)63u);
        rw->raster.originalPixels = rw->raster.cpPixels;
        rw->raster.depth = 16;
        rw->raster.cFormat = rwRASTERFORMAT565 >> 8;
        rw->gu_psm = 0;
        rw->mip_count = 1;
        sceKernelDcacheWritebackRange(rw->raster.cpPixels, rw->pixel_bytes);
        psp_gu_camera_texture_reserve(1);
    }
    return 1;
}

RwBool RwRasterDestroy(RwRaster* raster)
{
    if (!raster) return TRUE;
    psp_gu_on_raster_destroy(raster);
    PspRasterWrap* rw = (PspRasterWrap*)raster;
    if (raster->cType == rwRASTERTYPECAMERATEXTURE && rw->owned_blob)
        psp_gu_camera_texture_reserve(-1);
    if (rw->vram_pixels)
    {
        psp_gu_vram_release(rw->vram_pixels);
        rw->vram_pixels = NULL;
        rw->vram_gen = 0;
    }
    if (rw->owned_blob) RwFree(rw->owned_blob);
    RwFree(rw);
    return TRUE;
}

RwImage* RwImageSetFromRaster(RwImage* image, RwRaster* raster)
{
    if (!image || !image->cpPixels || !raster || !raster->cpPixels) return image;
    const PspRasterWrap* rw = (const PspRasterWrap*)raster;
    const int w = raster->width;
    const int h = raster->height;
    if (w <= 0 || h <= 0) return image;

    const int bpp = (rw->gu_psm == 4) ? 4 : (rw->gu_psm == 5) ? 8 : (rw->gu_psm == 3) ? 32 : 16;
    const int row_bytes = (w * bpp) / 8;
    const uint8_t* src = raster->cpPixels;
    uint8_t* unswizzled = NULL;

    if (rw->swizzled && row_bytes >= 16 && h >= 8 && (row_bytes % 16) == 0 && (h % 8) == 0)
    {
        unswizzled = (uint8_t*)RwMalloc((size_t)row_bytes * (size_t)h);
        if (unswizzled)
        {
            const int bx_count = row_bytes / 16;
            const int by_count = h / 8;
            const uint8_t* sp = src;
            for (int by = 0; by < by_count; ++by)
            {
                for (int bx = 0; bx < bx_count; ++bx)
                {
                    for (int r = 0; r < 8; ++r)
                    {
                        memcpy(unswizzled + (by * 8 + r) * row_bytes + bx * 16, sp, 16);
                        sp += 16;
                    }
                }
            }
            src = unswizzled;
        }
    }

    const int out_w = (image->width < w) ? image->width : w;
    const int out_h = (image->height < h) ? image->height : h;
    const int stride = (image->stride > 0) ? image->stride : (image->width * 4);

    for (int y = 0; y < out_h; ++y)
    {
        uint8_t* dst_row = image->cpPixels + y * stride;
        const uint8_t* src_row = src + y * row_bytes;
        for (int x = 0; x < out_w; ++x)
        {
            uint8_t* d = dst_row + x * 4;
            if (rw->gu_psm == 4 && raster->palette)
            {
                uint8_t byte_val = src_row[x >> 1];
                uint32_t idx = (x & 1) ? ((byte_val >> 4) & 0xFu) : (byte_val & 0xFu);
                memcpy(d, raster->palette + idx * 4, 4);
            }
            else if (rw->gu_psm == 5 && raster->palette)
            {
                uint32_t idx = src_row[x];
                memcpy(d, raster->palette + idx * 4, 4);
            }
            else if (rw->gu_psm == 0)
            {
                uint16_t v = (uint16_t)(src_row[x * 2] | (src_row[x * 2 + 1] << 8));
                d[0] = (uint8_t)(((v & 0x1Fu) * 255u) / 31u);
                d[1] = (uint8_t)((((v >> 5) & 0x3Fu) * 255u) / 63u);
                d[2] = (uint8_t)((((v >> 11) & 0x1Fu) * 255u) / 31u);
                d[3] = 255;
            }
            else if (rw->gu_psm == 2)
            {
                uint16_t v = (uint16_t)(src_row[x * 2] | (src_row[x * 2 + 1] << 8));
                d[0] = (uint8_t)((v & 0xFu) * 17u);
                d[1] = (uint8_t)(((v >> 4) & 0xFu) * 17u);
                d[2] = (uint8_t)(((v >> 8) & 0xFu) * 17u);
                d[3] = (uint8_t)(((v >> 12) & 0xFu) * 17u);
            }
            else
            {
                memcpy(d, src_row + x * 4, 4);
            }
        }
    }

    if (unswizzled) RwFree(unswizzled);
    return image;
}

RwTexture* RwTextureCreate(RwRaster* raster)
{
    RwTexture* t = (RwTexture*)RwCalloc(1, sizeof(RwTexture));
    if (t)
    {
        t->raster = raster;
        t->refCount = 1;
        rwLLLinkInitialize(&t->lInDictionary);
        tex_registry_add(t);
    }
    return t;
}

RwBool RwTextureDestroy(RwTexture* texture)
{
    if (!texture) return TRUE;
    if (--texture->refCount > 0) return TRUE;
    tex_registry_remove(texture);
    if (texture->dict) RwTexDictionaryRemoveTexture(texture);
    if (texture->raster) RwRasterDestroy(texture->raster);
    RwFree(texture);
    return TRUE;
}

__attribute__((optimize("Os")))
RwTexDictionary* RwTexDictionaryStreamRead(RwStream* stream)
{
    if (!stream || stream->type != rwSTREAMMEMORY) return NULL;
    ChunkHdr h;
    if (!read_chunk_hdr(stream, &h) || h.type != kChunkStruct || h.length < 4) return NULL;
    uint16_t texCount = 0, devId = 0;
    stream_read_exact(stream, &texCount, 2);
    stream_read_exact(stream, &devId, 2);
    if (h.length > 4) stream_skip(stream, h.length - 4);

    RwTexDictionary* dict = (RwTexDictionary*)RwCalloc(1, sizeof(RwTexDictionary));
    if (!dict) return NULL;
    rwLinkListInitialize(&dict->texturesInDict);
    PspMipColorCache* mip_cache = NULL;

    for (uint16_t i = 0; i < texCount; ++i)
    {
        RwUInt32 tn_len = 0;
        if (!RwStreamFindChunk(stream, kChunkTextureNative, &tn_len, NULL)) break;
        uint32_t tn_end = stream_pos(stream) + tn_len;

        ChunkHdr sh;
        if (read_chunk_hdr(stream, &sh) && sh.type == kChunkStruct && sh.length >= 112)
        {
            uint32_t st_start = stream_pos(stream);
            uint32_t platform = 0, filtAddr = 0;
            char name[32], mask[32];
            uint32_t meta[8];
            stream_read_exact(stream, &platform, 4);
            stream_read_exact(stream, &filtAddr, 4);
            stream_read_exact(stream, name, 32);
            stream_read_exact(stream, mask, 32);
            stream_read_exact(stream, meta, 32);

            if (platform == kPspFourCC)
            {
                uint32_t width = meta[0];
                uint32_t height = meta[1];
                uint32_t gu_psm = meta[2];
                uint32_t swizzled = meta[3];
                uint32_t mip_count = meta[4];
                uint32_t clut_count = meta[5];
                uint32_t clut_offset = meta[6];
                uint32_t pixel_offset = meta[7];

                int depth = (gu_psm == 4) ? 4 : (gu_psm == 5) ? 8 : (gu_psm == 3) ? 32 : 16;
                RwInt32 rfmt = (gu_psm == 4) ? (rwRASTERFORMATPAL4 | rwRASTERFORMAT8888)
                             : (gu_psm == 5) ? (rwRASTERFORMATPAL8 | rwRASTERFORMAT8888)
                             : (gu_psm == 0) ? rwRASTERFORMAT565
                             : (gu_psm == 2) ? rwRASTERFORMAT4444
                             : rwRASTERFORMAT8888;

                RwRaster* ras = RwRasterCreate((RwInt32)width, (RwInt32)height, depth, rfmt | rwRASTERTYPETEXTURE);
                if (ras)
                {
                    PspRasterWrap* rw = (PspRasterWrap*)ras;
                    rw->gu_psm = gu_psm;
                    rw->swizzled = swizzled;
                    rw->mip_count = 1;
                    const bool offsets_ok =
                        width > 0u && height > 0u &&
                        clut_offset <= sh.length &&
                        pixel_offset <= sh.length &&
                        pixel_offset >= clut_offset;
                    uint32_t clut_avail = offsets_ok ? ((pixel_offset - clut_offset) / 4u) : 0u;
                    if (clut_count > clut_avail) clut_count = clut_avail;
                    rw->clut_count = clut_count;
                    uint32_t data_bytes = offsets_ok ? (sh.length - clut_offset) : 0u;
                    rw->pixel_bytes = offsets_ok ? (sh.length - pixel_offset) : 0u;
                    uint32_t planned_mips = 1u;
                    uint32_t extra_mip_bytes = 0u;
                    bool gen_mips = false;
                    if (offsets_ok && mip_count >= 2u && mip_count <= 4u && (gu_psm == 5u || gu_psm == 4u) && swizzled)
                    {
                        uint32_t need = (gu_psm == 4u)
                            ? psp_t4_mip_chain_bytes(width, height, mip_count)
                            : psp_t8_mip_chain_bytes(width, height, mip_count);
                        if (need > 0u && rw->pixel_bytes >= need)
                        {
                            rw->mip_count = mip_count;
                        }
                    }
                    else if (offsets_ok && mip_count == 1u && gu_psm == 5 && swizzled && clut_count == 256 &&
                             pixel_offset - clut_offset >= 1024u &&
                             rw->pixel_bytes == width * height &&
                             !psp_mipmap_excluded_name(name) &&
                             psp_t8_mip_plan(width, height, planned_mips, extra_mip_bytes))
                    {
                        gen_mips = true;
                    }
                    if (data_bytes > 0)
                    {
                        void* blob = RwMalloc(data_bytes + (gen_mips ? extra_mip_bytes : 0u));
                        if (!blob && gen_mips)
                        {
                            gen_mips = false;
                            blob = RwMalloc(data_bytes);
                        }
                        if (blob)
                        {
                            stream_seek(stream, st_start + clut_offset);
                            if (!stream_read_exact(stream, blob, data_bytes))
                            {
                                RwFree(blob);
                                blob = NULL;
                                rw->pixel_bytes = 0u;
                                rw->clut_count = 0u;
                            }
                        }
                        if (blob)
                        {
                            rw->owned_blob = blob;
                            if (clut_count > 0)
                            {
                                ras->palette = (RwUInt8*)blob;
                                // PS2 CLUT alpha 127 (opaque 255>>1) converts to 253. Snap >=252
                                // to 255 so opaque textures disable GU_BLEND and pass prop checks.
                                for (uint32_t ci = 0; ci < clut_count; ++ci)
                                {
                                    if (ras->palette[ci * 4u + 3u] >= 252u)
                                        ras->palette[ci * 4u + 3u] = 255u;
                                }
                            }
                            ras->cpPixels = (RwUInt8*)blob + (pixel_offset - clut_offset);
                            ras->originalPixels = ras->cpPixels;
                            rw->has_alpha = raster_has_alpha(rw);
                            if (gen_mips)
                            {
                                if (!mip_cache)
                                {
                                    mip_cache = (PspMipColorCache*)RwCalloc(1, sizeof(PspMipColorCache));
                                }
                                if (!rw->has_alpha)
                                {
                                    psp_build_t8_swizzled_mips(ras->cpPixels, width, height,
                                                               planned_mips, ras->palette,
                                                               mip_cache);
                                }
                                else
                                {
                                    psp_build_t8_swizzled_alpha_mips(ras->cpPixels, width, height,
                                                                     planned_mips, ras->palette,
                                                                     mip_cache);
                                }
                                rw->mip_count = planned_mips;
                                rw->pixel_bytes += extra_mip_bytes;
                                data_bytes += extra_mip_bytes;
                            }
                            sceKernelDcacheWritebackRange(blob, data_bytes);
                        }
                    }

                    RwTexture* tex = RwTextureCreate(ras);
                    if (tex)
                    {
                        memcpy(tex->name, name, 32);
                        tex->name[31] = '\0';
                        memcpy(tex->mask, mask, 32);
                        tex->mask[31] = '\0';
                        tex->filterAddressing = filtAddr;
                        tex->dict = dict;
                        {
                            PspRasterWrap* rw_tex = (PspRasterWrap*)ras;
                            uint8_t dbf = 0u;
                            if (psp_wall_decal_depth_offset(tex->name, true, true) != 0u)
                                dbf |= PSP_DEPTH_BIAS_WALL_DECAL;
                            if (strcmp(tex->name, "light_glow_bc_blue") == 0 ||
                                strcmp(tex->name, "light_glow_bc_orange") == 0)
                                dbf |= PSP_DEPTH_BIAS_LAMP_GLOW;
                            if (strcmp(tex->name, "b2_SW_frozen") == 0 ||
                                strcmp(tex->name, "b2_SB_frozen") == 0)
                                dbf |= PSP_DEPTH_BIAS_FROZEN_2PASS;
                            rw_tex->depth_bias_flags = dbf;
                        }
                        rwLinkListAddLLLink(&dict->texturesInDict, &tex->lInDictionary);
                    }
                    else
                    {
                        RwRasterDestroy(ras);
                    }
                }
            }
        }
        stream_seek(stream, tn_end);
    }

    if (mip_cache) RwFree(mip_cache);
    ++s_stat_txds;
    return dict;
}

RwTexture* RwTexDictionaryRemoveTexture(RwTexture* texture)
{
    if (!texture) return NULL;
    if (texture->dict && texture->lInDictionary.next && texture->lInDictionary.prev)
    {
        rwLinkListRemoveLLLink(&texture->lInDictionary);
        rwLLLinkInitialize(&texture->lInDictionary);
        texture->dict = NULL;
    }
    return texture;
}

const RwTexDictionary* RwTexDictionaryForAllTextures(const RwTexDictionary* dict,
                                                     RwTextureCallBack fpCallBack, void* pData)
{
    if (!dict || !fpCallBack) return dict;
    RwLLLink* cur = rwLinkListGetFirstLLLink(&dict->texturesInDict);
    RwLLLink* end = (RwLLLink*)&dict->texturesInDict.link;
    while (cur != end)
    {
        RwLLLink* next = rwLLLinkGetNext(cur);
        RwTexture* tex = rwLLLinkGetData(cur, RwTexture, lInDictionary);
        if (!fpCallBack(tex, pData)) break;
        cur = next;
    }
    return dict;
}

RwBool RwTexDictionaryDestroy(RwTexDictionary* dict)
{
    if (!dict) return TRUE;
    RwLLLink* cur = rwLinkListGetFirstLLLink(&dict->texturesInDict);
    RwLLLink* end = rwLinkListGetTerminator(&dict->texturesInDict);
    while (cur != end)
    {
        RwLLLink* next = rwLLLinkGetNext(cur);
        RwTexture* tex = rwLLLinkGetData(cur, RwTexture, lInDictionary);
        RwTexDictionaryRemoveTexture(tex);
        RwTextureDestroy(tex);
        cur = next;
    }
    RwFree(dict);
    return TRUE;
}

// ============================================================================
// RpClump / RpAtomic / RpGeometry / RpSkin / RpMeshHeader
// ============================================================================
RpAtomic* RpAtomicCreate(void)
{
    RpAtomic* a = (RpAtomic*)RwCalloc(1, sizeof(RpAtomic));
    if (a)
    {
        a->renderCallBack = AtomicDefaultRenderCallBack;
        a->object.object.flags = rpATOMICCOLLISIONTEST | rpATOMICRENDER;
        rwLLLinkInitialize(&a->inClumpLink);
        rwLinkListInitialize(&a->llWorldSectorsInAtomic);
    }
    return a;
}

RpAtomic* RpAtomicSetGeometry(RpAtomic* atomic, RpGeometry* geometry, RwUInt32)
{
    if (!atomic) return NULL;
    if (atomic->geometry && atomic->geometry != geometry)
    {
        destroy_geometry_internal(atomic->geometry);
    }
    atomic->geometry = geometry;
    if (geometry)
    {
        geometry->refCount++;
        if (geometry->morphTarget)
        {
            atomic->boundingSphere = geometry->morphTarget[0].boundingSphere;
        }
    }
    return atomic;
}

RwBool RpAtomicDestroy(RpAtomic* atomic)
{
    if (!atomic) return TRUE;
    if (atomic->clump) RpClumpRemoveAtomic(atomic->clump, atomic);
    if (atomic->geometry) destroy_geometry_internal(atomic->geometry);
    RwFree(atomic);
    return TRUE;
}

RpClump* RpClumpAddAtomic(RpClump* clump, RpAtomic* atomic)
{
    if (clump && atomic)
    {
        atomic->clump = clump;
        rwLinkListAddLLLink(&clump->atomicList, &atomic->inClumpLink);
    }
    return clump;
}

RpClump* RpClumpRemoveAtomic(RpClump* clump, RpAtomic* atomic)
{
    if (clump && atomic && atomic->clump == clump)
    {
        if (atomic->inClumpLink.next && atomic->inClumpLink.prev)
        {
            rwLinkListRemoveLLLink(&atomic->inClumpLink);
            rwLLLinkInitialize(&atomic->inClumpLink);
        }
        atomic->clump = NULL;
    }
    return clump;
}

RwInt32 RpClumpGetNumAtomics(RpClump* clump)
{
    if (!clump) return 0;
    RwInt32 count = 0;
    RwLLLink* cur = rwLinkListGetFirstLLLink(&clump->atomicList);
    RwLLLink* end = rwLinkListGetTerminator(&clump->atomicList);
    while (cur != end)
    {
        ++count;
        cur = rwLLLinkGetNext(cur);
    }
    return count;
}

RpClump* RpClumpForAllAtomics(RpClump* clump, RpAtomicCallBack callback, void* pData)
{
    if (!clump || !callback) return clump;
    RwLLLink* cur = rwLinkListGetFirstLLLink(&clump->atomicList);
    RwLLLink* end = rwLinkListGetTerminator(&clump->atomicList);
    while (cur != end)
    {
        RwLLLink* next = rwLLLinkGetNext(cur);
        RpAtomic* a = rwLLLinkGetData(cur, RpAtomic, inClumpLink);
        if (!callback(a, pData)) break;
        cur = next;
    }
    return clump;
}

RwBool RpClumpDestroy(RpClump* clump)
{
    if (!clump) return TRUE;
    PspClumpWrap* cw = (PspClumpWrap*)clump;
    RwLLLink* cur = rwLinkListGetFirstLLLink(&clump->atomicList);
    RwLLLink* end = rwLinkListGetTerminator(&clump->atomicList);
    while (cur != end)
    {
        RwLLLink* next = rwLLLinkGetNext(cur);
        RpAtomic* a = rwLLLinkGetData(cur, RpAtomic, inClumpLink);
        RpClumpRemoveAtomic(clump, a);
        RpAtomicDestroy(a);
        cur = next;
    }
    if (cw->psp_env_pvs) RwFree(cw->psp_env_pvs);
    if (cw->psp_simp_batch) RwFree(cw->psp_simp_batch);
    if (cw->owned_frames)
    {
        for (RwInt32 i = 0; i < cw->owned_frame_count; ++i)
        {
            if (cw->owned_frames[i]) destroy_frame_internal(cw->owned_frames[i]);
        }
        RwFree(cw->owned_frames);
    }
    RwFree(cw);
    return TRUE;
}

__attribute__((optimize("Os")))
__attribute__((optimize("Os")))
RpClump* RpClumpStreamRead(RwStream* stream)
{
    if (!stream || stream->type != rwSTREAMMEMORY) return NULL;
    PspClumpWrap* cw = (PspClumpWrap*)RwCalloc(1, sizeof(PspClumpWrap));
    if (!cw) return NULL;
    RpClump* clump = &cw->clump;
    rwLinkListInitialize(&clump->atomicList);
    rwLinkListInitialize(&clump->lightList);
    rwLinkListInitialize(&clump->cameraList);

    ChunkHdr h;
    if (!read_chunk_hdr(stream, &h) || h.type != kChunkStruct || h.length < 4)
    {
        RpClumpDestroy(clump);
        return NULL;
    }
    uint32_t atomicCount = 0;
    stream_read_exact(stream, &atomicCount, 4);
    if (h.length > 4) stream_skip(stream, h.length - 4);

    // 1. FrameList (0x0E)
    RwFrame** frames = NULL;
    uint32_t numFrames = 0;
    bool clump_has_hanim = false;
    RwUInt32 fl_len = 0;
    if (RwStreamFindChunk(stream, kChunkFrameList, &fl_len, NULL))
    {
        uint32_t fl_end = stream_pos(stream) + fl_len;
        ChunkHdr fh;
        if (read_chunk_hdr(stream, &fh) && fh.type == kChunkStruct && fh.length >= 4)
        {
            uint32_t fs_end = stream_pos(stream) + fh.length;
            stream_read_exact(stream, &numFrames, 4);
            if (numFrames > 1024) numFrames = 0;
            if (numFrames > 0)
            {
                frames = (RwFrame**)RwCalloc(numFrames, sizeof(RwFrame*));
                int32_t* parents = (int32_t*)RwCalloc(numFrames, sizeof(int32_t));
                for (uint32_t i = 0; i < numFrames; ++i)
                {
                    frames[i] = RwFrameCreate();
                    float m12[12];
                    int32_t parent = -1;
                    uint32_t flags = 0;
                    stream_read_exact(stream, m12, 48);
                    stream_read_exact(stream, &parent, 4);
                    stream_read_exact(stream, &flags, 4);
                    if (frames[i])
                    {
                        RwMatrix* m = &frames[i]->modelling;
                        m->right.x = m12[0]; m->right.y = m12[1]; m->right.z = m12[2];
                        m->up.x    = m12[3]; m->up.y    = m12[4]; m->up.z    = m12[5];
                        m->at.x    = m12[6]; m->at.y    = m12[7]; m->at.z    = m12[8];
                        m->pos.x   = m12[9]; m->pos.y   = m12[10]; m->pos.z   = m12[11];
                        frames[i]->ltm = *m;
                    }
                    if (parents) parents[i] = parent;
                }
                // Link frame hierarchy
                for (uint32_t i = 0; i < numFrames; ++i)
                {
                    int32_t p = parents ? parents[i] : -1;
                    if (p >= 0 && (uint32_t)p < numFrames && frames[p] && frames[i])
                    {
                        frames[i]->object.parent = frames[p];
                        frames[i]->next = frames[p]->child;
                        frames[p]->child = frames[i];
                        frames[i]->root = frames[0];
                    }
                }
                if (parents) RwFree(parents);
                if (frames && frames[0]) clump->object.parent = frames[0];
                cw->owned_frames = frames;
                cw->owned_frame_count = (RwInt32)numFrames;
            }
            stream_seek(stream, fs_end);
        }

        // Frame extensions (0x11E RpHAnim)
        for (uint32_t i = 0; i < numFrames && stream_pos(stream) + 12 <= fl_end; ++i)
        {
            ChunkHdr ex;
            if (!read_chunk_hdr(stream, &ex)) break;
            uint32_t ex_end = stream_pos(stream) + ex.length;
            if (ex.type == kChunkExtension)
            {
                ChunkHdr sub;
                while (stream_pos(stream) + 12 <= ex_end)
                {
                    if (!read_chunk_hdr(stream, &sub)) break;
                    uint32_t sub_end = stream_pos(stream) + sub.length;
                    if (sub.type == kChunkHAnim && sub.length >= 12)
                    {
                        uint32_t ver = 0, nodeId = 0, numNodes = 0;
                        stream_read_exact(stream, &ver, 4);
                        stream_read_exact(stream, &nodeId, 4);
                        stream_read_exact(stream, &numNodes, 4);
                        if (numNodes > 0 && numNodes <= 128 && sub.length >= 20 + numNodes * 12)
                        {
                            uint32_t hflags = 0, keySize = 0;
                            stream_read_exact(stream, &hflags, 4);
                            stream_read_exact(stream, &keySize, 4);
                            RwUInt32* nFlags = (RwUInt32*)RwCalloc(numNodes, sizeof(RwUInt32));
                            RwInt32* nIDs = (RwInt32*)RwCalloc(numNodes, sizeof(RwInt32));
                            for (uint32_t k = 0; k < numNodes; ++k)
                            {
                                uint32_t nid = 0, nidx = 0, nf = 0;
                                stream_read_exact(stream, &nid, 4);
                                stream_read_exact(stream, &nidx, 4);
                                stream_read_exact(stream, &nf, 4);
                                if (nIDs) nIDs[k] = (RwInt32)nid;
                                if (nFlags) nFlags[k] = nf;
                            }
                            RpHAnimHierarchy* hier = RpHAnimHierarchyCreate(
                                (RwInt32)numNodes, nFlags, nIDs,
                                (RpHAnimHierarchyFlag)hflags, (RwInt32)keySize);
                            if (frames && frames[i] && hier)
                            {
                                RpHAnimFrameSetHierarchy(frames[i], hier);
                                clump_has_hanim = true;
                            }
                            if (nFlags) RwFree(nFlags);
                            if (nIDs) RwFree(nIDs);
                        }
                    }
                    stream_seek(stream, sub_end);
                }
            }
            stream_seek(stream, ex_end);
        }
        stream_seek(stream, fl_end);
    }

    // 2. GeometryList (0x1A)
    RpGeometry** geoms = NULL;
    uint32_t numGeoms = 0;
    RwUInt32 gl_len = 0;
    if (RwStreamFindChunk(stream, kChunkGeometryList, &gl_len, NULL))
    {
        uint32_t gl_end = stream_pos(stream) + gl_len;
        ChunkHdr gh;
        if (read_chunk_hdr(stream, &gh) && gh.type == kChunkStruct && gh.length >= 4)
        {
            uint32_t gs_end = stream_pos(stream) + gh.length;
            stream_read_exact(stream, &numGeoms, 4);
            stream_seek(stream, gs_end);
        }
        if (numGeoms > 0 && numGeoms <= 4096)
        {
            geoms = (RpGeometry**)RwCalloc(numGeoms, sizeof(RpGeometry*));
            for (uint32_t i = 0; i < numGeoms && stream_pos(stream) + 12 <= gl_end; ++i)
            {
                ChunkHdr item;
                if (!read_chunk_hdr(stream, &item)) break;
                uint32_t item_end = stream_pos(stream) + item.length;
                if (item.type == kChunkGeometry && geoms)
                {
                    geoms[i] = read_geometry_chunk(stream, item_end, clump_has_hanim);
                }
                stream_seek(stream, item_end);
            }
        }
        stream_seek(stream, gl_end);
    }

    // 3. Atomics (0x14)
    for (uint32_t i = 0; i < atomicCount; ++i)
    {
        RwUInt32 alen = 0;
        if (!RwStreamFindChunk(stream, kChunkAtomic, &alen, NULL)) break;
        uint32_t aend = stream_pos(stream) + alen;
        ChunkHdr ah;
        if (read_chunk_hdr(stream, &ah) && ah.type == kChunkStruct && ah.length >= 16)
        {
            uint32_t frameIdx = 0, geomIdx = 0, aflags = 0, unused = 0;
            stream_read_exact(stream, &frameIdx, 4);
            stream_read_exact(stream, &geomIdx, 4);
            stream_read_exact(stream, &aflags, 4);
            stream_read_exact(stream, &unused, 4);

            RpAtomic* atom = RpAtomicCreate();
            if (atom)
            {
                atom->object.object.flags = (RwUInt8)(aflags & 0xFF);
                if (frames && frameIdx < numFrames)
                {
                    RpAtomicSetFrame(atom, frames[frameIdx]);
                }
                if (geoms && geomIdx < numGeoms && geoms[geomIdx])
                {
                    RpAtomicSetGeometry(atom, geoms[geomIdx], 0);
                }
                RpClumpAddAtomic(clump, atom);
            }
        }
        stream_seek(stream, aend);
    }

    // 4. Optional trailing Clump Extension (0x03) carrying offline PVS1 / PSB1 payloads
    if (stream_pos(stream) + 12 <= stream->Type.memory.nSize)
    {
        uint32_t save_pos = stream_pos(stream);
        ChunkHdr cext;
        if (read_chunk_hdr(stream, &cext) && cext.type == kChunkExtension &&
            stream_pos(stream) + cext.length <= stream->Type.memory.nSize)
        {
            uint32_t cext_end = stream_pos(stream) + cext.length;
            while (stream_pos(stream) + 12 <= cext_end)
            {
                ChunkHdr eh;
                if (!read_chunk_hdr(stream, &eh)) break;
                uint32_t e_end = stream_pos(stream) + eh.length;
                if (e_end > cext_end) break;
                if (eh.type == PSP_ENV_PVS_CHUNK && eh.length >= sizeof(PspEnvPvsHeader) &&
                    eh.length <= 256u * 1024u && !cw->psp_env_pvs)
                {
                    void* pbuf = RwMalloc(eh.length);
                    if (pbuf && stream_read_exact(stream, pbuf, eh.length) &&
                        psp_env_pvs_valid(pbuf, eh.length))
                    {
                        cw->psp_env_pvs = pbuf;
                        cw->psp_env_pvs_size = eh.length;
                    }
                    else if (pbuf)
                    {
                        RwFree(pbuf);
                    }
                }
                else if (eh.type == PSP_SIMP_BATCH_CHUNK && eh.length >= sizeof(PspSimpBatchHeader) &&
                         eh.length <= 4u * 1024u * 1024u && !cw->psp_simp_batch)
                {
                    void* sbuf = RwMalloc(eh.length);
                    if (sbuf && stream_read_exact(stream, sbuf, eh.length) &&
                        psp_simp_batch_valid(sbuf, eh.length))
                    {
                        sceKernelDcacheWritebackRange(sbuf, eh.length);
                        cw->psp_simp_batch = sbuf;
                        cw->psp_simp_batch_size = eh.length;
                    }
                    else if (sbuf)
                    {
                        RwFree(sbuf);
                    }
                }
                stream_seek(stream, e_end);
            }
            stream_seek(stream, cext_end);
        }
        else
        {
            stream_seek(stream, save_pos);
        }
    }

    // Release local ref on geometries (owned now by atomics)
    if (geoms)
    {
        for (uint32_t i = 0; i < numGeoms; ++i)
        {
            if (geoms[i]) destroy_geometry_internal(geoms[i]);
        }
        RwFree(geoms);
    }

    ++s_stat_clumps;
    return clump;
}

RpGeometry* RpGeometryForAllMaterials(RpGeometry* geometry, RpMaterialCallBack fpCallBack, void* pData)
{
    if (!geometry || !fpCallBack || !geometry->matList.materials) return geometry;
    for (RwInt32 i = 0; i < geometry->matList.numMaterials; ++i)
    {
        RpMaterial* m = geometry->matList.materials[i];
        if (m && !fpCallBack(m, pData)) break;
    }
    return geometry;
}

RpMeshHeader* _rpMeshHeaderForAllMeshes(RpMeshHeader* meshHeader, RpMeshCallBack fpCallBack, void* pData)
{
    if (!meshHeader || !fpCallBack) return meshHeader;
    RpMesh* meshes = (RpMesh*)((uint8_t*)(meshHeader + 1) + meshHeader->firstMeshOffset);
    for (RwUInt16 i = 0; i < meshHeader->numMeshes; ++i)
    {
        if (!fpCallBack(&meshes[i], meshHeader, pData)) break;
    }
    return meshHeader;
}

RpMaterial* _rpMaterialListGetMaterial(const RpMaterialList* matList, RwInt32 matIndex)
{
    if (!matList || !matList->materials || matIndex < 0 || matIndex >= matList->numMaterials)
    {
        return NULL;
    }
    return matList->materials[matIndex];
}

// ============================================================================
// RpSkin getters
// ============================================================================
RpSkin* RpSkinGeometryGetSkin(RpGeometry* geometry)
{
    return geometry ? ((PspGeometryWrap*)geometry)->skin : NULL;
}

RwUInt32 RpSkinGetNumBones(RpSkin* skin)
{
    return skin ? skin->numBones : 0;
}

const RwMatrixWeights* RpSkinGetVertexBoneWeights(RpSkin* skin)
{
    return skin ? skin->vertexBoneWeights : NULL;
}

const RwUInt32* RpSkinGetVertexBoneIndices(RpSkin* skin)
{
    return skin ? skin->vertexBoneIndices : NULL;
}

const RwMatrix* RpSkinGetSkinToBoneMatrices(RpSkin* skin)
{
    return skin ? skin->skinToBoneMatrices : NULL;
}

RpAtomic* RpSkinAtomicSetType(RpAtomic* atomic, RpSkinType)
{
    return atomic;
}

RpAtomic* RpSkinAtomicSetHAnimHierarchy(RpAtomic* atomic, RpHAnimHierarchy* hierarchy)
{
    if (atomic && atomic->object.object.parent)
    {
        RpHAnimFrameSetHierarchy((RwFrame*)atomic->object.object.parent, hierarchy);
    }
    return atomic;
}

// ============================================================================
// RpMatFX
// ============================================================================
RpAtomic* RpMatFXAtomicEnableEffects(RpAtomic* atomic)
{
    return atomic;
}

RpMaterial* RpMatFXMaterialSetEffects(RpMaterial* material, RpMatFXMaterialFlags flags)
{
    if (material) ((PspMaterialWrap*)material)->matfx_flags = flags;
    return material;
}

RpMatFXMaterialFlags RpMatFXMaterialGetEffects(const RpMaterial* material)
{
    return material ? ((const PspMaterialWrap*)material)->matfx_flags : rpMATFXEFFECTNULL;
}

RpMaterial* RpMatFXMaterialSetupEnvMap(RpMaterial* material, RwTexture* texture, RwFrame*, RwBool, RwReal coeff)
{
    if (material)
    {
        PspMaterialWrap* mw = (PspMaterialWrap*)material;
        mw->env_tex = texture;
        mw->env_coeff = coeff;
    }
    return material;
}

RpMaterial* RpMatFXMaterialSetEnvMapCoefficient(RpMaterial* material, RwReal coeff)
{
    if (material) ((PspMaterialWrap*)material)->env_coeff = coeff;
    return material;
}

RpMaterial* RpMatFXMaterialSetupBumpMap(RpMaterial* material, RwTexture*, RwFrame*, RwReal)
{
    return material;
}

RpMaterial* RpMatFXMaterialSetBumpMapCoefficient(RpMaterial* material, RwReal)
{
    return material;
}

} // extern "C"
