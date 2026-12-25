#pragma once

#include "lod/LodTypes.h"

#include <vector>

namespace bedrocklod::lod {

struct SectionMeshResult {
    SectionKey           key{};
    std::vector<LodQuad> opaqueQuads;
    std::vector<LodQuad> waterQuads;
    uint16_t             maxHeightMap[kSectionColumns]{};
    uint32_t             topColorMap[kSectionColumns]{}; // Packed RGBA8888 (R|G<<8|B<<16|hint<<24) for 512x512 color clipmap
};

// Greedy 2D mesher with pure interval-subtraction side culling -> 12-byte vertex-pulled LodQuads.
class LodMesher {
public:
    static void BuildSectionMesh(const LodSection& sec,
                                 SectionMeshResult& out,
                                 bool enableProceduralFlora = true,
                                 bool lowVramTier = false);
};

} // namespace bedrocklod::lod
