#pragma once

#include "lod/LodTypes.h"

#include <vector>

namespace bedrocklod::lod {

struct SectionMeshResult {
    SectionKey           key{};
    std::vector<LodQuad> opaqueQuads;
    std::vector<LodQuad> waterQuads;
    uint16_t             maxHeightMap[kSectionColumns]{};
};

// Greedy 2D mesher with neighbor-column face culling -> 12-byte vertex-pulled LodQuads.
class LodMesher {
public:
    static void BuildSectionMesh(const LodSection& sec, SectionMeshResult& out);
};

} // namespace bedrocklod::lod
