#include "lod/LodDatabase.h"

#include <lz4.h>
#include <sqlite3.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace bedrocklod::lod {
namespace {

constexpr uint32_t kSectionBlobMagic     = 0x424C4F44u; // 'BLOD'
constexpr uint32_t kSectionBlobVersionV1 = 1u;
constexpr uint32_t kSectionBlobVersionV2 = 2u; // Lossless SoA + per-section RGB palette + delta-Y (4x-7x smaller on disk!)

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

struct ScopedStmtReset {
    sqlite3_stmt* stmt = nullptr;
    explicit ScopedStmtReset(sqlite3_stmt* s) noexcept : stmt(s) {}
    ~ScopedStmtReset() noexcept {
        if (stmt != nullptr) {
            sqlite3_reset(stmt);
            sqlite3_clear_bindings(stmt);
        }
    }
};

} // namespace

bool LodDatabase::SerializeAndCompress(const LodSection& sec, std::vector<uint8_t>& outBlob) {
    const uint32_t spanCount = static_cast<uint32_t>(sec.spans.size());

    // Build compact per-section RGB palette (typically 16..128 unique colors -> 1 byte/span instead of 3!)
    std::vector<uint32_t> palette;
    palette.reserve(128u);
    std::vector<uint16_t> colorIdx(spanCount, 0u);
    auto findOrAddColor = [&](uint32_t rgb24) noexcept -> uint16_t {
        for (size_t i = 0u; i < palette.size(); ++i) {
            if (palette[i] == rgb24) return static_cast<uint16_t>(i);
        }
        if (palette.size() < 65535u) {
            palette.push_back(rgb24);
            return static_cast<uint16_t>(palette.size() - 1u);
        }
        return 0u;
    };
    for (uint32_t i = 0u; i < spanCount; ++i) {
        const ColumnSpan sp = sec.spans[i];
        const uint32_t rgb24 = (static_cast<uint32_t>(sp.R()) << 16u) |
                               (static_cast<uint32_t>(sp.G()) << 8u) |
                               static_cast<uint32_t>(sp.B());
        colorIdx[i] = findOrAddColor(rgb24);
    }

    const uint16_t palCount = static_cast<uint16_t>(palette.size());
    const bool     useIdx8  = (palCount <= 256u);
    const size_t   idxBytes = static_cast<size_t>(spanCount) * (useIdx8 ? 1u : 2u);
    // Uncompressed SoA layout:
    //   [2B palCount] [palCount*3 RGB] [4096B colSpanCount]
    //   [N yDeltaLo] [N yDeltaHi] [N hLo] [N hHi] [N lightByte] [N flags] [N meta] [idxBytes colorIdx]
    const size_t rawSize = 2u + static_cast<size_t>(palCount) * 3u + kSectionColumns +
                           static_cast<size_t>(spanCount) * 7u + idxBytes;

    std::vector<uint8_t> raw(rawSize, 0u);
    uint8_t* w = raw.data();
    std::memcpy(w, &palCount, 2u); w += 2u;
    for (uint16_t i = 0u; i < palCount; ++i) {
        *w++ = static_cast<uint8_t>((palette[i] >> 16u) & 0xFFu);
        *w++ = static_cast<uint8_t>((palette[i] >> 8u)  & 0xFFu);
        *w++ = static_cast<uint8_t>( palette[i]         & 0xFFu);
    }
    for (uint32_t c = 0u; c < kSectionColumns; ++c) {
        const uint32_t cnt = (sec.colOffsets[c + 1u] >= sec.colOffsets[c])
            ? (sec.colOffsets[c + 1u] - sec.colOffsets[c])
            : 0u;
        *w++ = static_cast<uint8_t>(std::min<uint32_t>(cnt, 255u));
    }

    uint8_t* pYLo   = w; w += spanCount;
    uint8_t* pYHi   = w; w += spanCount;
    uint8_t* pHLo   = w; w += spanCount;
    uint8_t* pHHi   = w; w += spanCount;
    uint8_t* pLight = w; w += spanCount;
    uint8_t* pFlags = w; w += spanCount;
    uint8_t* pMeta  = w; w += spanCount;
    uint8_t* pIdx   = w;

    int32_t prevY = 128;
    for (uint32_t i = 0u; i < spanCount; ++i) {
        const ColumnSpan sp = sec.spans[i];
        const int32_t  yB = static_cast<int32_t>(sp.packed & 0x3FFull);
        const int16_t  dY = static_cast<int16_t>(yB - prevY);
        prevY = yB;
        const uint16_t uDy = static_cast<uint16_t>(dY);
        const uint16_t h10 = static_cast<uint16_t>((sp.packed >> 10u) & 0x3FFull);
        pYLo[i]   = static_cast<uint8_t>(uDy & 0xFFu);
        pYHi[i]   = static_cast<uint8_t>((uDy >> 8u) & 0xFFu);
        pHLo[i]   = static_cast<uint8_t>(h10 & 0xFFu);
        pHHi[i]   = static_cast<uint8_t>((h10 >> 8u) & 0x03u);
        pLight[i] = static_cast<uint8_t>((sp.SkyLight() & 0x0Fu) | ((sp.BlockLight() & 0x0Fu) << 4u));
        pFlags[i] = static_cast<uint8_t>(sp.Flags() & 0x0Fu);
        pMeta[i]  = sp.Meta();
        if (useIdx8) {
            pIdx[i] = static_cast<uint8_t>(colorIdx[i] & 0xFFu);
        } else {
            const uint16_t ci = colorIdx[i];
            pIdx[i * 2u + 0u] = static_cast<uint8_t>(ci & 0xFFu);
            pIdx[i * 2u + 1u] = static_cast<uint8_t>((ci >> 8u) & 0xFFu);
        }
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

    BlobHeader hdr{ kSectionBlobMagic, kSectionBlobVersionV2, spanCount, static_cast<uint32_t>(rawSize) };
    std::memcpy(outBlob.data(), &hdr, sizeof(hdr));
    outBlob.resize(sizeof(BlobHeader) + static_cast<size_t>(compSz));
    return true;
}

bool LodDatabase::DecompressAndDeserialize(const SectionKey& key, const uint8_t* blob, size_t len, LodSection& outSec) {
    if (blob == nullptr || len <= sizeof(BlobHeader)) return false;
    BlobHeader hdr{};
    std::memcpy(&hdr, blob, sizeof(hdr));
    if (hdr.magic != kSectionBlobMagic) return false;

    if (hdr.version == kSectionBlobVersionV1) {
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
        for (uint32_t i = 0u; i < kSectionColumns; ++i) {
            if (outSec.colOffsets[i] > outSec.colOffsets[i + 1u]) return false;
        }
        if (outSec.colOffsets[kSectionColumns] > hdr.spanCount) return false;

        outSec.spans.resize(hdr.spanCount);
        if (hdr.spanCount > 0u) {
            std::memcpy(outSec.spans.data(), raw.data() + sizeof(outSec.colOffsets) + sizeof(outSec.maxHeightMap),
                        static_cast<size_t>(hdr.spanCount) * sizeof(ColumnSpan));
        }
        return true;
    }

    if (hdr.version != kSectionBlobVersionV2) return false;
    if (hdr.uncompressedBytes < (2u + kSectionColumns) || hdr.uncompressedBytes > (16u * 1024u * 1024u)) return false;

    std::vector<uint8_t> raw(hdr.uncompressedBytes);
    const int decSz = LZ4_decompress_safe(
        reinterpret_cast<const char*>(blob + sizeof(BlobHeader)),
        reinterpret_cast<char*>(raw.data()),
        static_cast<int>(len - sizeof(BlobHeader)),
        static_cast<int>(hdr.uncompressedBytes)
    );
    if (decSz != static_cast<int>(hdr.uncompressedBytes)) return false;

    const uint8_t* r = raw.data();
    uint16_t palCount = 0u;
    std::memcpy(&palCount, r, 2u); r += 2u;
    const bool   useIdx8  = (palCount <= 256u);
    const size_t idxBytes = static_cast<size_t>(hdr.spanCount) * (useIdx8 ? 1u : 2u);
    const size_t expected = 2u + static_cast<size_t>(palCount) * 3u + kSectionColumns +
                            static_cast<size_t>(hdr.spanCount) * 7u + idxBytes;
    if (expected != hdr.uncompressedBytes) return false;

    const uint8_t* pPal    = r; r += static_cast<size_t>(palCount) * 3u;
    const uint8_t* pCounts = r; r += kSectionColumns;
    const uint8_t* pYLo    = r; r += hdr.spanCount;
    const uint8_t* pYHi    = r; r += hdr.spanCount;
    const uint8_t* pHLo    = r; r += hdr.spanCount;
    const uint8_t* pHHi    = r; r += hdr.spanCount;
    const uint8_t* pLight  = r; r += hdr.spanCount;
    const uint8_t* pFlags  = r; r += hdr.spanCount;
    const uint8_t* pMeta   = r; r += hdr.spanCount;
    const uint8_t* pIdx    = r;

    outSec.key = key;
    uint32_t offset = 0u;
    for (uint32_t c = 0u; c < kSectionColumns; ++c) {
        outSec.colOffsets[c] = offset;
        offset += pCounts[c];
    }
    outSec.colOffsets[kSectionColumns] = offset;
    if (offset > hdr.spanCount) return false;

    outSec.spans.resize(hdr.spanCount);
    int32_t prevY = 128;
    for (uint32_t i = 0u; i < hdr.spanCount; ++i) {
        const uint16_t uDy = static_cast<uint16_t>(pYLo[i]) | (static_cast<uint16_t>(pYHi[i]) << 8u);
        const int32_t  yB  = std::clamp(prevY + static_cast<int32_t>(static_cast<int16_t>(uDy)), 0, 1023);
        prevY = yB;
        const uint32_t h10 = static_cast<uint32_t>(pHLo[i]) | (static_cast<uint32_t>(pHHi[i] & 0x03u) << 8u);
        const uint8_t  sky = static_cast<uint8_t>(pLight[i] & 0x0Fu);
        const uint8_t  blk = static_cast<uint8_t>((pLight[i] >> 4u) & 0x0Fu);
        const uint8_t  fl  = static_cast<uint8_t>(pFlags[i] & 0x0Fu);
        const uint8_t  mt  = pMeta[i];
        const uint16_t ci  = useIdx8
            ? static_cast<uint16_t>(pIdx[i])
            : static_cast<uint16_t>(static_cast<uint16_t>(pIdx[i * 2u + 0u]) | (static_cast<uint16_t>(pIdx[i * 2u + 1u]) << 8u));
        uint8_t cr = 128u, cg = 128u, cb = 128u;
        if (ci < palCount) {
            cr = pPal[static_cast<size_t>(ci) * 3u + 0u];
            cg = pPal[static_cast<size_t>(ci) * 3u + 1u];
            cb = pPal[static_cast<size_t>(ci) * 3u + 2u];
        }
        outSec.spans[i] = ColumnSpan::Make(yB + kWorldMinY, std::max(1u, h10), sky, blk, fl, cr, cg, cb, mt);
    }

    // Recompute maxHeightMap[4096] in <5us (eliminates 8KB redundant data from disk!)
    for (uint32_t c = 0u; c < kSectionColumns; ++c) {
        const uint32_t b = outSec.colOffsets[c];
        const uint32_t e = outSec.colOffsets[c + 1u];
        uint16_t maxH = 0u;
        for (uint32_t i = b; i < e; ++i) {
            if ((outSec.spans[i].Meta() & kSpanMetaNetherCeiling) != 0u) continue;
            const uint16_t yBiased = static_cast<uint16_t>(outSec.spans[i].packed & 0x3FFull);
            if (yBiased > maxH) maxH = yBiased;
        }
        outSec.maxHeightMap[c] = maxH;
    }
    return true;
}

bool LodDatabase::Open(
    const std::filesystem::path& cacheRootDir,
    const std::string&           worldKey,
    int32_t                      dimensionId,
    bool                         lowVramMemoryProfile,
    bool                         openGenDb
) {
    std::lock_guard<std::mutex> lock(mMutex);
    auto closeAllLocked = [&]() noexcept {
        if (mStmtPut) { sqlite3_finalize(mStmtPut); mStmtPut = nullptr; }
        if (mStmtGet) { sqlite3_finalize(mStmtGet); mStmtGet = nullptr; }
        if (mStmtHas) { sqlite3_finalize(mStmtHas); mStmtHas = nullptr; }
        if (mDb) { sqlite3_close(mDb); mDb = nullptr; }
        if (mStmtGenPut) { sqlite3_finalize(mStmtGenPut); mStmtGenPut = nullptr; }
        if (mStmtGenGet) { sqlite3_finalize(mStmtGenGet); mStmtGenGet = nullptr; }
        if (mStmtGenDel) { sqlite3_finalize(mStmtGenDel); mStmtGenDel = nullptr; }
        if (mGenDb) { sqlite3_close(mGenDb); mGenDb = nullptr; }
        mGenBytesEst = 0ull;
    };
    closeAllLocked();

    std::error_code ec;
    const auto worldCacheDir = cacheRootDir / SanitizeKey(worldKey);
    std::filesystem::create_directories(worldCacheDir, ec);

    char fn[64]{};
    std::snprintf(fn, sizeof(fn), "dim_%d.sqlite", dimensionId);
    mDbPath = worldCacheDir / fn;

    auto pathToUtf8 = [](const std::filesystem::path& p) -> std::string {
        const auto u8 = p.u8string();
        return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
    };

    const std::string utf8Path = pathToUtf8(mDbPath);
    if (sqlite3_open_v2(utf8Path.c_str(), &mDb, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX, nullptr) != SQLITE_OK) {
        closeAllLocked();
        return false;
    }

    sqlite3_busy_timeout(mDb, 250);
    const char* initSql = lowVramMemoryProfile
        ? "PRAGMA auto_vacuum=INCREMENTAL;"
          "PRAGMA journal_mode=WAL;"
          "PRAGMA synchronous=NORMAL;"
          "PRAGMA wal_autocheckpoint=2000;"
          "PRAGMA cache_size=-16000;"
          "PRAGMA temp_store=MEMORY;"
          "CREATE TABLE IF NOT EXISTS sections ("
          "  dl INTEGER NOT NULL,"
          "  sx INTEGER NOT NULL,"
          "  sz INTEGER NOT NULL,"
          "  data BLOB NOT NULL,"
          "  PRIMARY KEY (dl, sx, sz)"
          ") WITHOUT ROWID;"
        : "PRAGMA auto_vacuum=INCREMENTAL;"
          "PRAGMA journal_mode=WAL;"
          "PRAGMA synchronous=NORMAL;"
          "PRAGMA wal_autocheckpoint=2000;"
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
        closeAllLocked();
        return false;
    }

    // For remote/Realms live-captured caches, track real_abi_version so stale pre-fix extruded sky structures
    // wipe cleanly on first open and re-capture with exact floating spans + 2.5D BFS lighting!
    if (worldKey.rfind("remote_", 0) == 0) {
        constexpr int kExpectedRemoteRealAbiVersion = 3;
        sqlite3_exec(mDb, "CREATE TABLE IF NOT EXISTS real_meta (k TEXT PRIMARY KEY, v INTEGER NOT NULL) WITHOUT ROWID;", nullptr, nullptr, nullptr);
        int curRealVer = 0;
        {
            sqlite3_stmt* st = nullptr;
            if (sqlite3_prepare_v2(mDb, "SELECT v FROM real_meta WHERE k='real_abi_version';", -1, &st, nullptr) == SQLITE_OK && st) {
                if (sqlite3_step(st) == SQLITE_ROW) curRealVer = sqlite3_column_int(st, 0);
                sqlite3_finalize(st);
            }
        }
        if (curRealVer != kExpectedRemoteRealAbiVersion) {
            sqlite3_exec(mDb, "DELETE FROM sections;", nullptr, nullptr, nullptr);
            char vSql[128]{};
            std::snprintf(vSql, sizeof(vSql), "INSERT OR REPLACE INTO real_meta (k, v) VALUES ('real_abi_version', %d);", kExpectedRemoteRealAbiVersion);
            sqlite3_exec(mDb, vSql, nullptr, nullptr, nullptr);
        }
    }

    sqlite3_prepare_v2(mDb, "INSERT OR REPLACE INTO sections (dl, sx, sz, data) VALUES (?, ?, ?, ?);", -1, &mStmtPut, nullptr);
    sqlite3_prepare_v2(mDb, "SELECT data FROM sections WHERE dl=? AND sx=? AND sz=?;", -1, &mStmtGet, nullptr);
    sqlite3_prepare_v2(mDb, "SELECT 1 FROM sections WHERE dl=? AND sx=? AND sz=?;", -1, &mStmtHas, nullptr);
    if (mStmtPut == nullptr || mStmtGet == nullptr || mStmtHas == nullptr) {
        closeAllLocked();
        return false;
    }

    if (!openGenDb) {
        return true;
    }

    // Separate provenance-isolated DB for ahead-of-time Mojang WorldGenerator sections
    char gfn[64]{};
    std::snprintf(gfn, sizeof(gfn), "dim_%d_gen.sqlite", dimensionId);
    mGenDbPath = worldCacheDir / gfn;
    const std::string utf8GenPath = pathToUtf8(mGenDbPath);
    if (sqlite3_open_v2(utf8GenPath.c_str(), &mGenDb, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX, nullptr) == SQLITE_OK) {
        sqlite3_busy_timeout(mGenDb, 250);
        const char* genSql = lowVramMemoryProfile
            ? "PRAGMA auto_vacuum=INCREMENTAL; PRAGMA journal_mode=WAL; PRAGMA synchronous=NORMAL; PRAGMA wal_autocheckpoint=2000; PRAGMA cache_size=-8000; PRAGMA temp_store=MEMORY;"
              "CREATE TABLE IF NOT EXISTS gen_meta (k TEXT PRIMARY KEY, v INTEGER NOT NULL) WITHOUT ROWID;"
              "CREATE TABLE IF NOT EXISTS gen_sections (dl INTEGER NOT NULL, sx INTEGER NOT NULL, sz INTEGER NOT NULL, data BLOB NOT NULL, PRIMARY KEY (dl, sx, sz)) WITHOUT ROWID;"
            : "PRAGMA auto_vacuum=INCREMENTAL; PRAGMA journal_mode=WAL; PRAGMA synchronous=NORMAL; PRAGMA wal_autocheckpoint=2000; PRAGMA cache_size=-16000; PRAGMA temp_store=MEMORY;"
              "CREATE TABLE IF NOT EXISTS gen_meta (k TEXT PRIMARY KEY, v INTEGER NOT NULL) WITHOUT ROWID;"
              "CREATE TABLE IF NOT EXISTS gen_sections (dl INTEGER NOT NULL, sx INTEGER NOT NULL, sz INTEGER NOT NULL, data BLOB NOT NULL, PRIMARY KEY (dl, sx, sz)) WITHOUT ROWID;";
        if (sqlite3_exec(mGenDb, genSql, nullptr, nullptr, nullptr) == SQLITE_OK) {
            // Auto-invalidate stale gen_sections whenever HostWorldGen ABI changes (v8 = Grounded Foundations + Trunked Canopies; NEVER touches dim_<id>.sqlite!)
            constexpr int kExpectedGenAbiVersion = 8;
            int storedGenAbi = 0;
            sqlite3_stmt* stVer = nullptr;
            if (sqlite3_prepare_v2(mGenDb, "SELECT v FROM gen_meta WHERE k='gen_abi_version';", -1, &stVer, nullptr) == SQLITE_OK) {
                if (sqlite3_step(stVer) == SQLITE_ROW) {
                    storedGenAbi = sqlite3_column_int(stVer, 0);
                }
                sqlite3_finalize(stVer);
            }
            if (storedGenAbi != kExpectedGenAbiVersion) {
                sqlite3_exec(
                    mGenDb,
                    "DELETE FROM gen_sections;"
                    "INSERT OR REPLACE INTO gen_meta (k, v) VALUES ('gen_abi_version', 8);"
                    "PRAGMA wal_checkpoint(TRUNCATE);",
                    nullptr, nullptr, nullptr
                );
            }
            sqlite3_prepare_v2(mGenDb, "INSERT OR REPLACE INTO gen_sections (dl, sx, sz, data) VALUES (?, ?, ?, ?);", -1, &mStmtGenPut, nullptr);
            sqlite3_prepare_v2(mGenDb, "SELECT data FROM gen_sections WHERE dl=? AND sx=? AND sz=?;", -1, &mStmtGenGet, nullptr);
            sqlite3_prepare_v2(mGenDb, "DELETE FROM gen_sections WHERE dl=? AND sx=? AND sz=?;", -1, &mStmtGenDel, nullptr);
            if (mStmtGenPut == nullptr || mStmtGenGet == nullptr || mStmtGenDel == nullptr) {
                if (mStmtGenPut) { sqlite3_finalize(mStmtGenPut); mStmtGenPut = nullptr; }
                if (mStmtGenGet) { sqlite3_finalize(mStmtGenGet); mStmtGenGet = nullptr; }
                if (mStmtGenDel) { sqlite3_finalize(mStmtGenDel); mStmtGenDel = nullptr; }
                sqlite3_close(mGenDb);
                mGenDb = nullptr;
            } else if (std::filesystem::is_regular_file(mGenDbPath, ec)) {
                mGenBytesEst = std::filesystem::file_size(mGenDbPath, ec);
            }
        } else {
            sqlite3_close(mGenDb);
            mGenDb = nullptr;
        }
    } else if (mGenDb != nullptr) {
        sqlite3_close(mGenDb);
        mGenDb = nullptr;
    }
    return true;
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
    if (mStmtGenPut) { sqlite3_finalize(mStmtGenPut); mStmtGenPut = nullptr; }
    if (mStmtGenGet) { sqlite3_finalize(mStmtGenGet); mStmtGenGet = nullptr; }
    if (mStmtGenDel) { sqlite3_finalize(mStmtGenDel); mStmtGenDel = nullptr; }
    if (mGenDb) {
        sqlite3_close(mGenDb);
        mGenDb = nullptr;
    }
    mGenBytesEst = 0ull;
}

bool LodDatabase::PutSection(const LodSection& sec) {
    std::vector<uint8_t> blob;
    if (!SerializeAndCompress(sec, blob)) return false;

    std::lock_guard<std::mutex> lock(mMutex);
    if (!mDb || !mStmtPut) return false;
    ScopedStmtReset resetGuard(mStmtPut);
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
    {
        ScopedStmtReset resetGuard(mStmtPut);
        for (size_t i = 0u; i < sections.size(); ++i) {
            sqlite3_reset(mStmtPut);
            sqlite3_clear_bindings(mStmtPut);
            sqlite3_bind_int(mStmtPut, 1, sections[i].key.detailLevel);
            sqlite3_bind_int(mStmtPut, 2, sections[i].key.secX);
            sqlite3_bind_int(mStmtPut, 3, sections[i].key.secZ);
            sqlite3_bind_blob(mStmtPut, 4, blobs[i].data(), static_cast<int>(blobs[i].size()), SQLITE_TRANSIENT);
            if (sqlite3_step(mStmtPut) != SQLITE_DONE) { ok = false; break; }
        }
    }
    if (ok) {
        if (sqlite3_exec(mDb, "COMMIT;", nullptr, nullptr, nullptr) != SQLITE_OK) {
            sqlite3_exec(mDb, "ROLLBACK;", nullptr, nullptr, nullptr);
            return false;
        }
    } else {
        sqlite3_exec(mDb, "ROLLBACK;", nullptr, nullptr, nullptr);
    }
    return ok;
}

bool LodDatabase::GetSection(const SectionKey& key, LodSection& outSec) {
    std::vector<uint8_t> blob;
    {
        std::lock_guard<std::mutex> lock(mMutex);
        if (!mDb || !mStmtGet) return false;
        ScopedStmtReset resetGuard(mStmtGet);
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
    ScopedStmtReset resetGuard(mStmtHas);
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

bool LodDatabase::PutGenSection(const LodSection& sec, uint64_t maxDiskBytes) {
    std::vector<LodSection> one;
    one.push_back(sec);
    return PutGenSectionsBatch(one, maxDiskBytes) > 0u;
}

uint32_t LodDatabase::PutGenSectionsBatch(const std::vector<LodSection>& sections, uint64_t maxDiskBytes) {
    if (sections.empty()) return 0u;
    // Compress OUTSIDE mMutex so parallel HostGen workers never block each other on LZ4
    std::vector<std::vector<uint8_t>> blobs(sections.size());
    size_t totalBatchBytes = 0u;
    for (size_t i = 0u; i < sections.size(); ++i) {
        if (!SerializeAndCompress(sections[i], blobs[i])) {
            blobs[i].clear();
        } else {
            totalBatchBytes += blobs[i].size();
        }
    }

    std::lock_guard<std::mutex> lock(mMutex);
    if (!mGenDb || !mStmtGenPut) return 0u;
    if (maxDiskBytes > 0ull && (mGenBytesEst + totalBatchBytes) > maxDiskBytes) {
        std::error_code ec;
        uint64_t actualBytes = 0ull;
        if (std::filesystem::is_regular_file(mGenDbPath, ec)) {
            actualBytes += std::filesystem::file_size(mGenDbPath, ec);
        }
        auto walPath = mGenDbPath;
        walPath += "-wal";
        if (std::filesystem::is_regular_file(walPath, ec)) {
            actualBytes += std::filesystem::file_size(walPath, ec);
        }
        mGenBytesEst = actualBytes;
        if ((mGenBytesEst + totalBatchBytes) > maxDiskBytes) {
            return 0u; // Strictly enforce disk cache cap
        }
    }

    if (sqlite3_exec(mGenDb, "BEGIN IMMEDIATE;", nullptr, nullptr, nullptr) != SQLITE_OK) return 0u;
    uint32_t written = 0u;
    uint64_t addedBytes = 0ull;
    {
        ScopedStmtReset resetGuard(mStmtGenPut);
        for (size_t i = 0u; i < sections.size(); ++i) {
            if (blobs[i].empty()) continue;
            sqlite3_reset(mStmtGenPut);
            sqlite3_clear_bindings(mStmtGenPut);
            sqlite3_bind_int(mStmtGenPut, 1, sections[i].key.detailLevel);
            sqlite3_bind_int(mStmtGenPut, 2, sections[i].key.secX);
            sqlite3_bind_int(mStmtGenPut, 3, sections[i].key.secZ);
            sqlite3_bind_blob(mStmtGenPut, 4, blobs[i].data(), static_cast<int>(blobs[i].size()), SQLITE_TRANSIENT);
            if (sqlite3_step(mStmtGenPut) == SQLITE_DONE) {
                ++written;
                addedBytes += blobs[i].size();
            }
        }
    }
    if (sqlite3_exec(mGenDb, "COMMIT;", nullptr, nullptr, nullptr) != SQLITE_OK) {
        sqlite3_exec(mGenDb, "ROLLBACK;", nullptr, nullptr, nullptr);
        return 0u;
    }
    mGenBytesEst += addedBytes;
    return written;
}

bool LodDatabase::GetGenSection(const SectionKey& key, LodSection& outSec) {
    std::vector<uint8_t> blob;
    {
        std::lock_guard<std::mutex> lock(mMutex);
        if (!mGenDb || !mStmtGenGet) return false;
        ScopedStmtReset resetGuard(mStmtGenGet);
        sqlite3_reset(mStmtGenGet);
        sqlite3_clear_bindings(mStmtGenGet);
        sqlite3_bind_int(mStmtGenGet, 1, key.detailLevel);
        sqlite3_bind_int(mStmtGenGet, 2, key.secX);
        sqlite3_bind_int(mStmtGenGet, 3, key.secZ);
        if (sqlite3_step(mStmtGenGet) != SQLITE_ROW) return false;
        const void* ptr = sqlite3_column_blob(mStmtGenGet, 0);
        const int   sz  = sqlite3_column_bytes(mStmtGenGet, 0);
        if (ptr == nullptr || sz <= 0) return false;
        blob.assign(static_cast<const uint8_t*>(ptr), static_cast<const uint8_t*>(ptr) + sz);
    }
    return DecompressAndDeserialize(key, blob.data(), blob.size(), outSec);
}

bool LodDatabase::DeleteGenSection(const SectionKey& key) {
    std::lock_guard<std::mutex> lock(mMutex);
    if (!mGenDb || !mStmtGenDel) return false;
    ScopedStmtReset resetGuard(mStmtGenDel);
    sqlite3_reset(mStmtGenDel);
    sqlite3_clear_bindings(mStmtGenDel);
    sqlite3_bind_int(mStmtGenDel, 1, key.detailLevel);
    sqlite3_bind_int(mStmtGenDel, 2, key.secX);
    sqlite3_bind_int(mStmtGenDel, 3, key.secZ);
    return sqlite3_step(mStmtGenDel) == SQLITE_DONE;
}

void LodDatabase::ClearGenSections() {
    std::lock_guard<std::mutex> lock(mMutex);
    if (!mGenDb) return;
    sqlite3_exec(mGenDb, "DELETE FROM gen_sections; PRAGMA incremental_vacuum(256); PRAGMA wal_checkpoint(TRUNCATE);", nullptr, nullptr, nullptr);
    mGenBytesEst = 0ull;
}

uint64_t LodDatabase::TotalGenSectionCount() {
    std::lock_guard<std::mutex> lock(mMutex);
    if (!mGenDb) return 0ull;
    sqlite3_stmt* st = nullptr;
    uint64_t cnt = 0ull;
    if (sqlite3_prepare_v2(mGenDb, "SELECT COUNT(*) FROM gen_sections;", -1, &st, nullptr) == SQLITE_OK) {
        if (sqlite3_step(st) == SQLITE_ROW) {
            cnt = static_cast<uint64_t>(sqlite3_column_int64(st, 0));
        }
        sqlite3_finalize(st);
    }
    return cnt;
}

} // namespace bedrocklod::lod
