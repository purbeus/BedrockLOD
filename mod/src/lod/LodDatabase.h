#pragma once

#include "lod/LodTypes.h"

#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

struct sqlite3;
struct sqlite3_stmt;

namespace bedrocklod::lod {

// Crash-safe persistent SQLite WAL + LZ4 section database:
//   BedrockRuntime/lod_cache/<world_key>/dim_<id>.sqlite
class LodDatabase {
public:
    LodDatabase() = default;
    ~LodDatabase() { Close(); }

    LodDatabase(const LodDatabase&) = delete;
    LodDatabase& operator=(const LodDatabase&) = delete;

    bool Open(
        const std::filesystem::path& cacheRootDir,
        const std::string&           worldKey,
        int32_t                      dimensionId,
        bool                         lowVramMemoryProfile = false,
        bool                         openGenDb = true
    );
    void Close() noexcept;
    [[nodiscard]] bool IsOpen() const noexcept { return mDb != nullptr; }

    bool PutSection(const LodSection& sec);
    bool PutSectionsBatch(const std::vector<LodSection>& sections);
    bool GetSection(const SectionKey& key, LodSection& outSec);
    bool HasSection(const SectionKey& key);
    bool ListSectionsAtLevel(uint8_t detailLevel, std::vector<SectionKey>& outKeys);

    // Separate provenance-isolated cache for ahead-of-time Mojang WorldGenerator sections
    // (stored in dim_<id>_gen.sqlite with strict disk budget enforcement; real sections always supersede).
    bool     PutGenSection(const LodSection& sec, uint64_t maxDiskBytes);
    uint32_t PutGenSectionsBatch(const std::vector<LodSection>& sections, uint64_t maxDiskBytes);
    bool     GetGenSection(const SectionKey& key, LodSection& outSec);
    bool     DeleteGenSection(const SectionKey& key);
    void     ClearGenSections();

    [[nodiscard]] uint64_t TotalSectionCount();
    [[nodiscard]] uint64_t TotalGenSectionCount();
    [[nodiscard]] std::filesystem::path DbPath() const noexcept { return mDbPath; }

private:
    static bool SerializeAndCompress(const LodSection& sec, std::vector<uint8_t>& outBlob);
    static bool DecompressAndDeserialize(const SectionKey& key, const uint8_t* blob, size_t len, LodSection& outSec);

    mutable std::mutex    mMutex;
    sqlite3*              mDb          = nullptr;
    sqlite3_stmt*         mStmtPut     = nullptr;
    sqlite3_stmt*         mStmtGet     = nullptr;
    sqlite3_stmt*         mStmtHas     = nullptr;
    sqlite3*              mGenDb       = nullptr;
    sqlite3_stmt*         mStmtGenPut  = nullptr;
    sqlite3_stmt*         mStmtGenGet  = nullptr;
    sqlite3_stmt*         mStmtGenDel  = nullptr;
    uint64_t              mGenBytesEst = 0ull;
    std::filesystem::path mDbPath;
    std::filesystem::path mGenDbPath;
};

} // namespace bedrocklod::lod
