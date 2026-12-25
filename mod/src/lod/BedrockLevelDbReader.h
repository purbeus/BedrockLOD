#pragma once

#include "core/BlockColorTable.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

namespace bedrocklod::lod {

struct DecodedSubChunk {
    int8_t                       subY = 0; // -4..19 (worldY = subY * 16 + ly)
    std::vector<core::BlockVisual> palette;
    std::vector<uint16_t>        blocks;   // 4096 entries in XZY order: (x<<8)|(z<<4)|y
    std::vector<uint8_t>         waterMask;// 4096 entries: 1 if layer-1 waterlogged
};

struct DecodedChunk {
    int32_t                      cx          = 0;
    int32_t                      cz          = 0;
    int32_t                      dimensionId = 0; // 0=Overworld, 1=Nether, 2=End
    int32_t                      finalized   = 2;
    std::vector<DecodedSubChunk> subChunks;
    uint16_t                     biomes2d[256]{}; // fallback/surface biome ID per (x | z<<4)
    bool                         hasBiomes   = false;
};

struct WorldDbStats {
    std::string worldName;
    std::string worldKey;
    uint32_t    liveSstFiles       = 0u;
    uint32_t    walFiles           = 0u;
    uint32_t    totalChunkKeys     = 0u;
    uint32_t    decodedChunks      = 0u;
    uint32_t    decodedSubChunks   = 0u;
    uint32_t    corruptBlocksSkipped = 0u;
};

struct ChunkCoordKey {
    int32_t dim = 0;
    int32_t cx  = 0;
    int32_t cz  = 0;
    bool operator==(const ChunkCoordKey& o) const noexcept = default;
};

struct ChunkCoordKeyHash {
    size_t operator()(const ChunkCoordKey& k) const noexcept {
        uint64_t h = static_cast<uint64_t>(static_cast<uint32_t>(k.cx)) * 73856093ull;
        h ^= static_cast<uint64_t>(static_cast<uint32_t>(k.cz)) * 83492791ull;
        h ^= static_cast<uint64_t>(static_cast<uint32_t>(k.dim)) * 19349663ull;
        return static_cast<size_t>(h ^ (h >> 32u));
    }
};

// Live-safe, strictly READ-ONLY Bedrock LevelDB reader.
// Never opens or creates db/LOCK; uses FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE
// so it can safely stream chunks from an actively-open Minecraft Bedrock save!
class BedrockLevelDbReader {
public:
    BedrockLevelDbReader() = default;
    ~BedrockLevelDbReader();

    // Scans CURRENT + MANIFEST-* + live .ldb tables + active .log WAL.
    bool OpenReadOnly(const std::filesystem::path& worldDir);

    [[nodiscard]] const WorldDbStats& Stats() const noexcept { return mStats; }
    [[nodiscard]] const std::vector<ChunkCoordKey>& DiscoveredChunks() const noexcept { return mChunkList; }

    // Decodes a single chunk (all subchunks + biomes) by reading its records directly from .ldb/.log files.
    bool ReadChunk(int32_t dim, int32_t cx, int32_t cz, DecodedChunk& outChunk) const;

    // Streams all chunks in a dimension (or all dimensions if filterDim < 0) with multi-threaded decode!
    uint32_t StreamAllChunks(
        int32_t                                         filterDim,
        uint32_t                                        numThreads,
        const std::function<void(DecodedChunk&&)>&      onChunk
    ) const;

    static std::string ReadWorldName(const std::filesystem::path& worldDir);

private:
    struct RecordLoc {
        uint64_t seq      = 0ull;
        uint32_t fileIdx  = 0u;   // index into mFiles
        uint64_t blockOff = 0ull; // for .ldb: data block offset; for .log: inline buffer idx
        uint32_t blockSz  = 0u;
        uint32_t valOff   = 0u;   // offset inside decompressed block / inline value
        uint32_t valLen   = 0u;
        bool     isInline = false;
        bool     isDeleted = false;
    };

    struct ChunkFileIndex {
        int32_t   finalizedState = 2; // default finalized if tag absent
        uint64_t  finalizedSeq   = 0ull;
        bool      finalizedSeen  = false;
        RecordLoc data3d{};
        bool      data3dSeen     = false;
        bool      hasData3d      = false;
        std::unordered_map<int8_t, RecordLoc> subChunks;
    };

    struct SstFileInfo {
        uint64_t              fileNumber = 0ull;
        std::filesystem::path path;
        bool                  isWal = false;
    };

    bool ParseManifest(const std::filesystem::path& dbDir, std::vector<uint64_t>& outLdbNums, std::vector<uint64_t>& outLogNums);
    void IndexSstFile(uint32_t fileIdx);
    void IndexWalFile(uint32_t fileIdx);
    void RecordKeyValue(const uint8_t* key, size_t keyLen, uint64_t seq, bool isDel,
                        uint32_t fileIdx, uint64_t blockOff, uint32_t blockSz,
                        uint32_t valOff, uint32_t valLen, const uint8_t* inlineVal);

    bool ReadRecordBytes(const RecordLoc& loc, std::vector<uint8_t>& out) const;

    uint64_t                                                           mReaderEpoch = 0ull;
    std::filesystem::path                                              mWorldDir;
    std::filesystem::path                                              mDbDir;
    WorldDbStats                                                       mStats{};
    std::vector<SstFileInfo>                                           mFiles;
    std::vector<std::vector<uint8_t>>                                  mInlineValues; // for WAL records
    std::unordered_map<ChunkCoordKey, ChunkFileIndex, ChunkCoordKeyHash> mChunkIndex;
    std::vector<ChunkCoordKey>                                         mChunkList;
};

// Shared subchunk/biome decoders (also usable for unit tests)
bool DecodeBedrockSubChunk(int8_t subY, const uint8_t* data, size_t len, DecodedSubChunk& out);
bool DecodeBedrockData3D(const uint8_t* data, size_t len, uint16_t outBiomes2d[256]);

} // namespace bedrocklod::lod
