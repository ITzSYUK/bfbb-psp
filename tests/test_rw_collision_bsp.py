"""Host tests for native RW3.5 0x011D RpCollBSPTree traversal in rw_collision.cpp."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]

STUB_HEADERS = {
    "rwplcore.h": """#pragma once
#include <stdint.h>
typedef int32_t RwInt32;
typedef uint32_t RwUInt32;
typedef int16_t RwInt16;
typedef uint16_t RwUInt16;
typedef int8_t RwInt8;
typedef uint8_t RwUInt8;
typedef float RwReal;
typedef int32_t RwBool;
#ifndef TRUE
#define TRUE 1
#endif
#ifndef FALSE
#define FALSE 0
#endif
struct RwV3d { RwReal x, y, z; };
struct RwSphere { RwV3d center; RwReal radius; };
struct RwBBox { RwV3d sup; RwV3d inf; };
struct RwLine { RwV3d start; RwV3d end; };
struct RwMatrix { RwV3d right; RwUInt32 flags; RwV3d up; RwUInt32 pad1; RwV3d at; RwUInt32 pad2; RwV3d pos; RwUInt32 pad3; };
struct RwRGBA { RwUInt8 red, green, blue, alpha; };
struct RwObject { RwUInt8 type; RwUInt8 subType; RwUInt8 flags; RwUInt8 privateFlags; void* parent; };
struct RwObjectHasFrame { RwObject object; };
struct RwFrame { RwObject object; RwMatrix modelling; RwMatrix ltm; };
struct RwRaster { int dummy; };
struct RwTexture { RwRaster* raster; };
struct RwCamera { int dummy; };
enum RwFrustumTestResult { rwSPHEREINSIDE, rwSPHEREBOUNDARY, rwSPHEREOUTSIDE };
struct RxPipeline { int dummy; };
struct RwIm2DVertex { int dummy; };
typedef uint16_t RwImVertexIndex;
typedef int RwRenderState;
typedef int RwPrimitiveType;
struct RwMatrixWeights { RwReal w0, w1, w2, w3; };
#ifdef __cplusplus
extern "C" {
#endif
RwMatrix* RwFrameGetLTM(RwFrame* frame);
#ifdef __cplusplus
}
#endif
""",
    "rwcore.h": "#pragma once\n#include <rwplcore.h>\n",
    "rpworld.h": """#pragma once
#include <rwplcore.h>
struct RpTriangle { RwUInt16 vertIndex[3]; RwUInt16 matIndex; };
struct RpMorphTarget { RwSphere boundingSphere; RwV3d* verts; RwV3d* normals; };
struct RpGeometry {
    RwObject object;
    RwInt32 numTriangles;
    RwInt32 numVertices;
    RpTriangle* triangles;
    RpMorphTarget* morphTarget;
};
struct RpAtomic {
    RwObjectHasFrame object;
    RpGeometry* geometry;
    RwSphere boundingSphere;
};
struct RpMaterial { RwTexture* texture; RwRGBA color; };
struct RpClump { int dummy; };
struct RpWorld { int dummy; };
struct RpWorldSector { int dummy; };
""",
    "rpskin.h": "#pragma once\n#include <rpworld.h>\n",
    "rphanim.h": "#pragma once\n#include <rpworld.h>\nstruct RpHAnimHierarchy { int dummy; };\n",
    "rpmatfx.h": "#pragma once\n#include <rpworld.h>\ntypedef int RpMatFXMaterialFlags;\n",
    "rpcollbsptree.h": """#pragma once
#include <rwplcore.h>
struct RpCollBSPBranchNode {
    RwUInt16 type;
    RwUInt8 leftType;
    RwUInt8 rightType;
    RwUInt16 leftNode;
    RwUInt16 rightNode;
    RwReal leftValue;
    RwReal rightValue;
};
struct RpCollBSPLeafNode {
    RwUInt16 numPolygons;
    RwUInt16 firstPolygon;
};
struct RpCollBSPTree {
    RwUInt32 numLeafNodes;
    RpCollBSPBranchNode* branchNodes;
    RpCollBSPLeafNode* leafNodes;
    RwBBox bbox;
};
""",
    "rpcollis.h": """#pragma once
#include <rpworld.h>
#include <rpcollbsptree.h>
enum RpIntersectType {
    rpINTERSECTNONE = 0,
    rpINTERSECTLINE = 1,
    rpINTERSECTPOINT = 2,
    rpINTERSECTSPHERE = 3,
    rpINTERSECTBOX = 4,
    rpINTERSECTATOMIC = 5
};
union RpIntersectData {
    RwLine line;
    RwV3d point;
    RwSphere sphere;
    RwBBox box;
    void* object;
};
struct RpIntersection {
    RpIntersectData t;
    RpIntersectType type;
};
struct RpCollisionTriangle {
    RwV3d normal;
    RwV3d point;
    RwInt32 index;
    RwV3d* vertices[3];
};
struct RpCollisionData {
    RpCollBSPTree* tree;
    RwUInt16* triangleMap;
};
typedef RpCollisionTriangle* (*RpIntersectionCallBackGeometryTriangle)(
    RpIntersection* intersection, RpCollisionTriangle* collTriangle, RwReal distance, void* data);
typedef RpCollisionTriangle* (*RpIntersectionCallBackWorldTriangle)(
    RpIntersection* intersection, RpWorldSector* sector, RpCollisionTriangle* collTriangle, RwReal distance, void* data);
#ifdef __cplusplus
extern "C" {
#endif
extern RwInt32 _rpCollisionGeometryDataOffset;
#define RpCollisionGeometryGetData(g) (*(RpCollisionData**)((RwUInt8*)(g) + _rpCollisionGeometryDataOffset))
RpWorld* RpCollisionWorldForAllIntersections(RpWorld* world, RpIntersection* intersection,
                                             RpIntersectionCallBackWorldTriangle callBack, void* data);
RpAtomic* RpAtomicForAllIntersections(RpAtomic* atomic, RpIntersection* intersection,
                                      RpIntersectionCallBackGeometryTriangle callBack, void* data);
#ifdef __cplusplus
}
#endif
""",
    "rtintsec.h": """#pragma once
#include <rwplcore.h>
#ifdef __cplusplus
extern "C" {
#endif
RwBool RtIntersectionSphereTriangle(RwSphere* sphere, RwV3d* v0, RwV3d* v1, RwV3d* v2,
                                    RwV3d* normal, RwReal* distance);
RwBool RtIntersectionBBoxTriangle(RwBBox* box, RwV3d* v0, RwV3d* v1, RwV3d* v2);
#ifdef __cplusplus
}
#endif
""",
}


class RwCollisionBspTests(unittest.TestCase):
    def test_bsp_matches_linear_scan_under_sanitizers(self):
        if not shutil.which("g++"):
            self.skipTest("Host g++ unavailable; run in WSL")
        with tempfile.TemporaryDirectory() as tmp:
            inc = Path(tmp)
            for name, content in STUB_HEADERS.items():
                (inc / name).write_text(content, encoding="utf-8")
            exe = inc / "rw_collision_bsp"
            subprocess.run(
                [
                    "g++", "-std=c++98", "-O2", "-Wall", "-Wextra",
                    "-fsanitize=address,undefined",
                    "-I", str(inc),
                    "-I", str(ROOT / "src/port/rw"),
                    "-I", str(ROOT / "src/port/include"),
                    str(ROOT / "tests/cpp/rw_collision_bsp.cpp"),
                    "-o", str(exe),
                ],
                check=True,
                capture_output=True,
                text=True,
            )
            res = subprocess.run([str(exe)], check=True, capture_output=True, text=True)
            self.assertIn("all tests passed", res.stdout)


if __name__ == "__main__":
    unittest.main()
