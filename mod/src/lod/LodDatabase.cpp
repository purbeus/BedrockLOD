#include "lod/LodDatabase.h"

#include <lz4.h>
#include <sqlite3.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace bedrocklod::lod {
namespace {

constexpr uint32_t kSectionBlobMagic   = 0x424C4F44u; // 'BLOD'
constexpr uint32_t kSectionBlobVersion = 1u;

struct BlobHeader {
    uint32_t magic;
    uint32_t version;
    uint32_t spanCount;
    uint32_t uncompressedBytes;
};

std::string SanitizeKey(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '=' || c == '+') {
            out.push_back(c);
        } else {
            out.push_back('_');
        }
    }
    return out.empty() ? std::string("default_world") : out;
}

} // namespace

bool LodDatabase::SerializeAndCompress(const LodSection& sec, std::vector<uint8_t>& outBlob) {
    const uint32_t spanCount = static_cast<uint32_t>(sec.spans.size());
    const size_t offsetsBytes = sizeof(sec.colOffsets);
    const size_t hmapBytes    = sizeof(sec.maxHeightMap);
    const size_t spansBytes   = static_cast<size_t>(spanCount) * sizeof(ColumnSpan);
    const size_t rawSize      = offsetsBytes + hmapBytes + spansBytes;

    std::vector<uint8_t> raw(rawSize);
    std::memcpy(raw.data(), sec.colOffsets, offsetsBytes);
    std::memcpy(raw.data() + offsetsBytes, sec.maxHeightMap, hmapBytes);
    if (spansBytes > 0u) {
        std::memcpy(raw.data() + offsetsBytes + hmapBytes, sec.spans.data(), spansBytes);
    }

    const int maxDst = LZ4_compressBound(static_cast<int>(rawSize));
    if (maxDst <= 0) return false;
    outBlob.resize(sizeof(BlobHeader) + static_cast<size_t>(maxDst));

    const int compSz = LZ4_compress_default(
        reinterpret_cast<const char*>(raw.data()),
        reinterpret_cast<char*>(outBlob.data() + sizeof(BlobHeader)),
        static_cast<int>(rawSize),
        maxDst
    );
    if (compSz <= 0) return false;

    BlobHeader hdr{ kSectionBlobMagic, kSectionBlobVersion, spanCount, static_cast<uint32_t>(rawSize) };
    std::memcpy(outBlob.data(), &hdr, sizeof(hdr));
    outBlob.resize(sizeof(BlobHeader) + static_cast<size_t>(compSz));
    return true;
}

bool LodDatabase::DecompressAndDeserialize(const SectionKey& key, const uint8_t* blob, size_t len, LodSection& outSec) {
    if (blob == nullptr || len <= sizeof(BlobHeader)) return false;
    BlobHeader hdr{};
    std::memcpy(&hdr, blob, sizeof(hdr));
    if (hdr.magic != kSectionBlobMagic || hdr.version != kSectionBlobVersion) return false;

    const size_t expectedRaw = sizeof(outSec.colOffsets) + sizeof(outSec.maxHeightMap) + static_cast<size_t>(hdr.spanCount) * sizeof(ColumnSpan);
    if (hdr.uncompressedBytes != expectedRaw || expectedRaw > (16u * 1024u * 1024u)) return false;

    std::vector<uint8_t> raw(expectedRaw);
    const int decSz = LZ4_decompress_safe(
        reinterpret_cast<const char*>(blob + sizeof(BlobHeader)),
        reinterpret_cast<char*>(raw.data()),
        static_cast<int>(len - sizeof(BlobHeader)),
        static_cast<int>(expectedRaw)
    );
    if (decSz != static_cast<int>(expectedRaw)) return false;

    outSec.key = key;
    std::memcpy(outSec.colOffsets, raw.data(), sizeof(outSec.colOffsets));
    std::memcpy(outSec.maxHeightMap, raw.data() + sizeof(outSec.colOffsets), sizeof(outSec.maxHeightMap));
    outSec.spans.resize(hdr.spanCount);
    if (hdr.spanCount > 0u) {
        std::memcpy(outSec.spans.data(), raw.data() + sizeof(outSec.colOffsets) + sizeof(outSec.maxHeightMap),
                    static_cast<size_t>(hdr.spanCount) * sizeof(ColumnSpan));
    }
    return true;
}

bool LodDatabase::Open(
    const std::filesystem::path& cacheRootDir,
    const std::string&           worldKey,
    int32_t                      dimensionId,
    bool                         lowVramMemoryProfile
) {
    std::lock_guard<std::mutex> lock(mMutex);
    if (mDb != nullptr) {
        // Close existing inside lock
        if (mStmtPut) { sqlite3_finalize(mStmtPut); mStmtPut = nullptr; }
        if (mStmtGet) { sqlite3_finalize(mStmtGet); mStmtGet = nullptr; }
        if (mStmtHas) { sqlite3_finalize(mStmtHas); mStmtHas = nullptr; }
        sqlite3_close(mDb);
        mDb = nullptr;
    }

    std::error_code ec;
    const auto worldCacheDir = cacheRootDir / SanitizeKey(worldKey);
    std::filesystem::create_directories(worldCacheDir, ec);

    char fn[64]{};
    std::snprintf(fn, sizeof(fn), "dim_%d.sqlite", dimensionId);
    mDbPath = worldCacheDir / fn;

    const std::string utf8Path = mDbPath.string();
    if (sqlite3_open_v2(utf8Path.c_str(), &mDb, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX, nullptr) != SQLITE_OK) {
        if (mDb) { sqlite3_close(mDb); mDb = nullptr; }
        return false;
    }

    sqlite3_busy_timeout(mDb, 3000);
    const char* initSql = lowVramMemoryProfile
        ? "PRAGMA journal_mode=WAL;"
          "PRAGMA synchronous=NORMAL;"
          "PRAGMA cache_size=-16000;"
          "PRAGMA temp_store=MEMORY;"
          "CREATE TABLE IF NOT EXISTS sections ("
          "  dl INTEGER NOT NULL,"
          "  sx INTEGER NOT NULL,"
          "  sz INTEGER NOT NULL,"
          "  data BLOB NOT NULL,"
          "  PRIMARY KEY (dl, sx, sz)"
          ") WITHOUT ROWID;"
        : "PRAGMA journal_mode=WAL;"
          "PRAGMA synchronous=NORMAL;"
          "PRAGMA cache_size=-32000;"
          "PRAGMA temp_store=MEMORY;"
          "CREATE TABLE IF NOT EXISTS sections ("
          "  dl INTEGER NOT NULL,"
          "  sx INTEGER NOT NULL,"
          "  sz INTEGER NOT NULL,"
          "  data BLOB NOT NULL,"
          "  PRIMARY KEY (dl, sx, sz)"
          ") WITHOUT ROWID;";

    if (sqlite3_exec(mDb, initSql, nullptr, nullptr, nullptr) != SQLITE_OK) {
        sqlite3_close(mDb);
        mDb = nullptr;
        return false;
    }

    sqlite3_prepare_v2(mDb, "INSERT OR REPLACE INTO sections (dl, sx, sz, data) VALUES (?, ?, ?, ?);", -1, &mStmtPut, nullptr);
    sqlite3_prepare_v2(mDb, "SELECT data FROM sections WHERE dl=? AND sx=? AND sz=?;", -1, &mStmtGet, nullptr);
    sqlite3_prepare_v2(mDb, "SELECT 1 FROM sections WHERE dl=? AND sx=? AND sz=?;", -1, &mStmtHas, nullptr);
    return (mStmtPut != nullptr && mStmtGet != nullptr && mStmtHas != nullptr);
}

void LodDatabase::Close() noexcept {
    std::lock_guard<std::mutex> lock(mMutex);
    if (mStmtPut) { sqlite3_finalize(mStmtPut); mStmtPut = nullptr; }
    if (mStmtGet) { sqlite3_finalize(mStmtGet); mStmtGet = nullptr; }
    if (mStmtHas) { sqlite3_finalize(mStmtHas); mStmtHas = nullptr; }
    if (mDb) {
        sqlite3_close(mDb);
        mDb = nullptr;
    }
}

bool LodDatabase::PutSection(const LodSection& sec) {
    std::vector<uint8_t> blob;
    if (!SerializeAndCompress(sec, blob)) return false;

    std::lock_guard<std::mutex> lock(mMutex);
    if (!mDb || !mStmtPut) return false;
    sqlite3_reset(mStmtPut);
    sqlite3_clear_bindings(mStmtPut);
    sqlite3_bind_int(mStmtPut, 1, sec.key.detailLevel);
    sqlite3_bind_int(mStmtPut, 2, sec.key.secX);
    sqlite3_bind_int(mStmtPut, 3, sec.key.secZ);
    sqlite3_bind_blob(mStmtPut, 4, blob.data(), static_cast<int>(blob.size()), SQLITE_TRANSIENT);
    return sqlite3_step(mStmtPut) == SQLITE_DONE;
}

bool LodDatabase::PutSectionsBatch(const std::vector<LodSection>& sections) {
    if (sections.empty()) return true;
    std::vector<std::vector<uint8_t>> blobs(sections.size());
    for (size_t i = 0u; i < sections.size(); ++i) {
        if (!SerializeAndCompress(sections[i], blobs[i])) return false;
    }

    std::lock_guard<std::mutex> lock(mMutex);
    if (!mDb || !mStmtPut) return false;
    if (sqlite3_exec(mDb, "BEGIN IMMEDIATE;", nullptr, nullptr, nullptr) != SQLITE_OK) return false;
    bool ok = true;
    for (size_t i = 0u; i < sections.size(); ++i) {
        sqlite3_reset(mStmtPut);
        sqlite3_clear_bindings(mStmtPut);
        sqlite3_bind_int(mStmtPut, 1, sections[i].key.detailLevel);
        sqlite3_bind_int(mStmtPut, 2, sections[i].key.secX);
        sqlite3_bind_int(mStmtPut, 3, sections[i].key.secZ);
        sqlite3_bind_blob(mStmtPut, 4, blobs[i].data(), static_cast<int>(blobs[i].size()), SQLITE_TRANSIENT);
        if (sqlite3_step(mStmtPut) != SQLITE_DONE) { ok = false; break; }
    }
    sqlite3_exec(mDb, ok ? "COMMIT;" : "ROLLBACK;", nullptr, nullptr, nullptr);
    return ok;
}

bool LodDatabase::GetSection(const SectionKey& key, LodSection& outSec) {
    std::vector<uint8_t> blob;
    {
        std::lock_guard<std::mutex> lock(mMutex);
        if (!mDb || !mStmtGet) return false;
        sqlite3_reset(mStmtGet);
        sqlite3_clear_bindings(mStmtGet);
        sqlite3_bind_int(mStmtGet, 1, key.detailLevel);
        sqlite3_bind_int(mStmtGet, 2, key.secX);
        sqlite3_bind_int(mStmtGet, 3, key.secZ);
        if (sqlite3_step(mStmtGet) != SQLITE_ROW) return false;
        const void* ptr = sqlite3_column_blob(mStmtGet, 0);
        const int   sz  = sqlite3_column_bytes(mStmtGet, 0);
        if (ptr == nullptr || sz <= 0) return false;
        blob.assign(static_cast<const uint8_t*>(ptr), static_cast<const uint8_t*>(ptr) + sz);
    }
    return DecompressAndDeserialize(key, blob.data(), blob.size(), outSec);
}

bool LodDatabase::HasSection(const SectionKey& key) {
    std::lock_guard<std::mutex> lock(mMutex);
    if (!mDb || !mStmtHas) return false;
    sqlite3_reset(mStmtHas);
    sqlite3_clear_bindings(mStmtHas);
    sqlite3_bind_int(mStmtHas, 1, key.detailLevel);
    sqlite3_bind_int(mStmtHas, 2, key.secX);
    sqlite3_bind_int(mStmtHas, 3, key.secZ);
    return sqlite3_step(mStmtHas) == SQLITE_ROW;
}

bool LodDatabase::ListSectionsAtLevel(uint8_t detailLevel, std::vector<SectionKey>& outKeys) {
    outKeys.clear();
    std::lock_guard<std::mutex> lock(mMutex);
    if (!mDb) return false;
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(mDb, "SELECT sx, sz FROM sections WHERE dl=?;", -1, &st, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_int(st, 1, detailLevel);
    while (sqlite3_step(st) == SQLITE_ROW) {
        outKeys.push_back(SectionKey{ detailLevel, sqlite3_column_int(st, 0), sqlite3_column_int(st, 1) });
    }
    sqlite3_finalize(st);
    return true;
}

uint64_t LodDatabase::TotalSectionCount() {
    std::lock_guard<std::mutex> lock(mMutex);
    if (!mDb) return 0ull;
    sqlite3_stmt* st = nullptr;
    uint64_t cnt = 0ull;
    if (sqlite3_prepare_v2(mDb, "SELECT COUNT(*) FROM sections;", -1, &st, nullptr) == SQLITE_OK) {
        if (sqlite3_step(st) == SQLITE_ROW) {
            cnt = static_cast<uint64_t>(sqlite3_column_int64(st, 0));
        }
        sqlite3_finalize(st);
    }
    return cnt;
}

} // namespace bedrocklod::lod
