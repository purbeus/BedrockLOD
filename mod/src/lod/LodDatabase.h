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
        bool                         lowVramMemoryProfile = false
    );
    void Close() noexcept;
    [[nodiscard]] bool IsOpen() const noexcept { return mDb != nullptr; }

    bool PutSection(const LodSection& sec);
    bool PutSectionsBatch(const std::vector<LodSection>& sections);
    bool GetSection(const SectionKey& key, LodSection& outSec);
    bool HasSection(const SectionKey& key);
    bool ListSectionsAtLevel(uint8_t detailLevel, std::vector<SectionKey>& outKeys);

    [[nodiscard]] uint64_t TotalSectionCount();
    [[nodiscard]] std::filesystem::path DbPath() const noexcept { return mDbPath; }

private:
    static bool SerializeAndCompress(const LodSection& sec, std::vector<uint8_t>& outBlob);
    static bool DecompressAndDeserialize(const SectionKey& key, const uint8_t* blob, size_t len, LodSection& outSec);

    mutable std::mutex    mMutex;
    sqlite3*              mDb       = nullptr;
    sqlite3_stmt*         mStmtPut  = nullptr;
    sqlite3_stmt*         mStmtGet  = nullptr;
    sqlite3_stmt*         mStmtHas  = nullptr;
    std::filesystem::path mDbPath;
};

} // namespace bedrocklod::lod
