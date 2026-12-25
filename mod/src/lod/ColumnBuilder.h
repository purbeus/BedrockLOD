#pragma once

#include "lod/BedrockLevelDbReader.h"
#include "lod/LodTypes.h"

#include <array>
#include <cstdint>
#include <vector>

namespace bedrocklod::lod {

// 16x16 chunk column representation (intermediate before packing 4x4 chunks into a 64x64 DL0 LodSection)
struct ChunkColumns16x16 {
    int32_t                 cx = 0;
    int32_t                 cz = 0;
    int32_t                 dimensionId = 0;
    uint32_t                colOffsets[257]{};
    std::vector<ColumnSpan> spans;
    uint16_t                maxHeight[256]{};
};

class ColumnBuilder {
public:
    // Builds multi-layer vertical ColumnSpans for a decoded 16x16 Bedrock chunk (Overworld, Nether, or End).
    static void BuildChunkColumns(const DecodedChunk& chunk, ChunkColumns16x16& out);

    // Assembles up to 16 ChunkColumns16x16 (4x4 grid) into a 64x64 DL 0 LodSection.
    // Missing chunks in the 4x4 block remain empty columns.
    static void AssembleSectionDL0(
        int32_t                                      secX,
        int32_t                                      secZ,
        const ChunkColumns16x16* const               chunks4x4[16], // [lz * 4 + lx]
        LodSection&                                  outSection
    );

    // Stack-only 6-block 2.5D BFS blocklight propagation across a DL0 section (lights streets, grass & adjacent walls).
    static void PropagateSectionBlockLight(LodSection& sec) noexcept;

    // Downsamples 2x2 child sections at detail level N into 1 parent section at detail level N+1.
    // children2x2 indexed as [dz * 2 + dx] (may contain nullptrs for unseeded quadrants).
    static void Downsample2x2(
        uint8_t                  parentDetailLevel,
        int32_t                  parentSecX,
        int32_t                  parentSecZ,
        const LodSection* const  children2x2[4],
        LodSection&              outParent
    );
};

} // namespace bedrocklod::lod
