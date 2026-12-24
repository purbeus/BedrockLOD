#include "lod/BedrockLevelDbReader.h"
#include "lod/ColumnBuilder.h"
#include "lod/LodDatabase.h"
#include "lod/LodMesher.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

std::filesystem::path FindDefaultBedrockWorldsRoot() {
    wchar_t appData[MAX_PATH]{};
    if (GetEnvironmentVariableW(L"APPDATA", appData, MAX_PATH) > 0u) {
        const auto usersDir = std::filesystem::path(appData) / L"Minecraft Bedrock" / L"Users";
        std::error_code ec;
        if (std::filesystem::is_directory(usersDir, ec)) {
            for (const auto& u : std::filesystem::directory_iterator(usersDir, ec)) {
                const auto mw = u.path() / L"games" / L"com.mojang" / L"minecraftWorlds";
                if (std::filesystem::is_directory(mw, ec)) return mw;
            }
        }
    }
    return {};
}

void PrintUsage() {
    std::printf(
        "BedrockLOD-Seeder - Live-Safe Read-Only Bedrock LevelDB -> SQLite WAL LOD Seeder\n"
        "Usage:\n"
        "  BedrockLOD-Seeder.exe <world_dir> [--out <lod_cache_dir>] [--threads N] [--dim all|0|1|2]\n"
        "  BedrockLOD-Seeder.exe --list [--out <lod_cache_dir>]\n"
    );
}

void ListLocalWorlds() {
    const auto root = FindDefaultBedrockWorldsRoot();
    if (root.empty()) {
        std::printf("Could not locate Minecraft Bedrock minecraftWorlds directory.\n");
        return;
    }
    std::printf("Detected Bedrock saves in %s:\n", root.string().c_str());
    std::error_code ec;
    int idx = 0;
    for (const auto& e : std::filesystem::directory_iterator(root, ec)) {
        if (!e.is_directory(ec)) continue;
        if (!std::filesystem::is_directory(e.path() / L"db", ec)) continue;
        const std::string name = bedrocklod::lod::BedrockLevelDbReader::ReadWorldName(e.path());
        std::printf("  [%2d] %-16s  \"%s\"\n       %s\n",
                    ++idx, e.path().filename().string().c_str(), name.c_str(), e.path().string().c_str());
    }
}

inline int32_t FloorDiv4(int32_t v) noexcept {
    return (v >= 0) ? (v >> 2) : -(((-v) + 3) >> 2);
}

inline int32_t FloorDiv2(int32_t v) noexcept {
    return (v >= 0) ? (v >> 1) : -(((-v) + 1) >> 1);
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        PrintUsage();
        return 1;
    }

    std::filesystem::path worldDir;
    std::filesystem::path outCacheDir;
    uint32_t numThreads = 0u;
    int32_t  filterDim  = -1; // all
    bool     listOnly   = false;

    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--list") == 0) {
            listOnly = true;
        } else if (std::strcmp(argv[i], "--help") == 0 || std::strcmp(argv[i], "-h") == 0) {
            PrintUsage();
            return 0;
        } else if (std::strcmp(argv[i], "--out") == 0 && i + 1 < argc) {
            outCacheDir = argv[++i];
        } else if (std::strcmp(argv[i], "--threads") == 0 && i + 1 < argc) {
            numThreads = static_cast<uint32_t>(std::max(1, std::atoi(argv[++i])));
        } else if (std::strcmp(argv[i], "--dim") == 0 && i + 1 < argc) {
            const char* dv = argv[++i];
            if (std::strcmp(dv, "all") == 0) filterDim = -1;
            else filterDim = std::atoi(dv);
        } else if (argv[i][0] != '-') {
            worldDir = argv[i];
        }
    }

    if (listOnly) {
        ListLocalWorlds();
        return 0;
    }

    if (worldDir.empty()) {
        std::fprintf(stderr, "[BedrockLOD-Seeder] Missing <world_dir>.\n");
        PrintUsage();
        return 1;
    }

    if (outCacheDir.empty()) {
        wchar_t exeBuf[MAX_PATH]{};
        GetModuleFileNameW(nullptr, exeBuf, MAX_PATH);
        const auto exeDir = std::filesystem::path(exeBuf).parent_path();
        if (exeDir.has_parent_path() && std::filesystem::is_directory(exeDir.parent_path() / L"lod_cache")) {
            outCacheDir = exeDir.parent_path() / L"lod_cache";
        } else {
            outCacheDir = exeDir / L"lod_cache";
        }
    }

    const auto tStart = std::chrono::steady_clock::now();
    std::printf("[BedrockLOD-Seeder] Opening LevelDB read-only (zero LOCK): %s\n", worldDir.string().c_str());

    bedrocklod::lod::BedrockLevelDbReader reader;
    if (!reader.OpenReadOnly(worldDir)) {
        std::fprintf(stderr, "[BedrockLOD-Seeder] Failed to open Bedrock LevelDB at %s\n", worldDir.string().c_str());
        return 2;
    }

    const auto& st = reader.Stats();
    const auto tIdx = std::chrono::steady_clock::now();
    const double idxMs = std::chrono::duration<double, std::milli>(tIdx - tStart).count();
    std::printf("[BedrockLOD-Seeder] World=\"%s\" Key=%s | SST=%u WAL=%u | ChunkKeys=%u FinalizedChunks=%zu (%.1f ms)\n",
                st.worldName.c_str(), st.worldKey.c_str(), st.liveSstFiles, st.walFiles,
                st.totalChunkKeys, reader.DiscoveredChunks().size(), idxMs);
    std::fflush(stdout);

    // Group decoded ChunkColumns16x16 by (dim, secX, secZ)
    struct SecCoord {
        int32_t dim, sx, sz;
        bool operator<(const SecCoord& o) const noexcept {
            if (dim != o.dim) return dim < o.dim;
            if (sx != o.sx) return sx < o.sx;
            return sz < o.sz;
        }
    };
    struct SecBucket {
        bedrocklod::lod::ChunkColumns16x16 chunks[16];
        bool                               present[16]{};
    };

    std::mutex bucketMutex;
    std::map<SecCoord, SecBucket> buckets;
    uint64_t totalSubChunks = 0ull;

    const uint32_t decoded = reader.StreamAllChunks(filterDim, numThreads, [&](bedrocklod::lod::DecodedChunk&& ch) {
        bedrocklod::lod::ChunkColumns16x16 cols{};
        bedrocklod::lod::ColumnBuilder::BuildChunkColumns(ch, cols);
        const int32_t sx = FloorDiv4(ch.cx);
        const int32_t sz = FloorDiv4(ch.cz);
        const int32_t lx = ch.cx - sx * 4;
        const int32_t lz = ch.cz - sz * 4;
        const uint32_t slot = static_cast<uint32_t>(lz * 4 + lx);

        std::lock_guard<std::mutex> lk(bucketMutex);
        auto& b = buckets[SecCoord{ ch.dimensionId, sx, sz }];
        b.chunks[slot]  = std::move(cols);
        b.present[slot] = true;
        totalSubChunks += ch.subChunks.size();
    });

    const auto tDec = std::chrono::steady_clock::now();
    const double decMs = std::chrono::duration<double, std::milli>(tDec - tIdx).count();
    std::printf("[BedrockLOD-Seeder] Decoded %u chunks (%llu subchunks) into %zu DL0 sections (%.1f ms)\n",
                decoded, static_cast<unsigned long long>(totalSubChunks), buckets.size(), decMs);
    std::fflush(stdout);

    // Assemble DL 0 -> hierarchical DL 1..6 and write per-dimension SQLite WAL databases
    for (int32_t dim = 0; dim <= 2; ++dim) {
        if (filterDim >= 0 && dim != filterDim) continue;

        std::unordered_map<bedrocklod::lod::SectionKey, bedrocklod::lod::LodSection, bedrocklod::lod::SectionKeyHash> curLevel;
        for (const auto& [sc, b] : buckets) {
            if (sc.dim != dim) continue;
            const bedrocklod::lod::ChunkColumns16x16* ptrs[16]{};
            for (int k = 0; k < 16; ++k) ptrs[k] = b.present[k] ? &b.chunks[k] : nullptr;
            bedrocklod::lod::LodSection sec{};
            bedrocklod::lod::ColumnBuilder::AssembleSectionDL0(sc.sx, sc.sz, ptrs, sec);
            if (!sec.Empty()) {
                curLevel[sec.key] = std::move(sec);
            }
        }
        if (curLevel.empty()) continue;

        bedrocklod::lod::LodDatabase db;
        if (!db.Open(outCacheDir, st.worldKey, dim, false)) {
            std::fprintf(stderr, "[BedrockLOD-Seeder] Failed to open SQLite DB for dim=%d\n", dim);
            return 3;
        }

        uint64_t dimQuadsSample = 0ull;
        uint64_t totalWritten   = 0ull;
        for (uint8_t dl = 0u; dl <= bedrocklod::lod::kMaxDetailLevel && !curLevel.empty(); ++dl) {
            std::vector<bedrocklod::lod::LodSection> batch;
            batch.reserve(256u);
            for (auto& [k, sec] : curLevel) {
                if (dl == 0u && dimQuadsSample == 0u) {
                    bedrocklod::lod::SectionMeshResult mr{};
                    bedrocklod::lod::LodMesher::BuildSectionMesh(sec, mr);
                    dimQuadsSample = mr.opaqueQuads.size() + mr.waterQuads.size();
                }
                batch.push_back(sec);
                if (batch.size() >= 256u) {
                    if (!db.PutSectionsBatch(batch)) {
                        std::fprintf(stderr, "[BedrockLOD-Seeder] SQLite batch write failed at dim=%d DL=%u\n", dim, dl);
                        return 4;
                    }
                    totalWritten += batch.size();
                    batch.clear();
                }
            }
            if (!batch.empty()) {
                if (!db.PutSectionsBatch(batch)) {
                    std::fprintf(stderr, "[BedrockLOD-Seeder] SQLite batch write failed at dim=%d DL=%u\n", dim, dl);
                    return 4;
                }
                totalWritten += batch.size();
                batch.clear();
            }
            std::printf("  dim=%d DL%u: %zu sections stored\n", dim, dl, curLevel.size());
            std::fflush(stdout);

            if (dl == bedrocklod::lod::kMaxDetailLevel) break;

            // Build parent coordinates for DL+1
            std::unordered_map<bedrocklod::lod::SectionKey, std::array<const bedrocklod::lod::LodSection*, 4>, bedrocklod::lod::SectionKeyHash> parentGroups;
            for (const auto& [k, sec] : curLevel) {
                const int32_t psx = FloorDiv2(k.secX);
                const int32_t psz = FloorDiv2(k.secZ);
                const int32_t qx  = k.secX - psx * 2;
                const int32_t qz  = k.secZ - psz * 2;
                parentGroups[bedrocklod::lod::SectionKey{ static_cast<uint8_t>(dl + 1u), psx, psz }][static_cast<size_t>(qz * 2 + qx)] = &sec;
            }

            std::unordered_map<bedrocklod::lod::SectionKey, bedrocklod::lod::LodSection, bedrocklod::lod::SectionKeyHash> nextLevel;
            for (const auto& [pk, children] : parentGroups) {
                bedrocklod::lod::LodSection pSec{};
                bedrocklod::lod::ColumnBuilder::Downsample2x2(pk.detailLevel, pk.secX, pk.secZ, children.data(), pSec);
                if (!pSec.Empty()) {
                    nextLevel[pk] = std::move(pSec);
                }
            }
            curLevel = std::move(nextLevel);
        }

        const auto dbSizeKb = std::filesystem::file_size(db.DbPath()) / 1024ull;
        std::printf("[BedrockLOD-Seeder] Saved %s (%llu total sections across DL0..6, %llu KB, sample DL0 section=%llu quads)\n",
                    db.DbPath().string().c_str(),
                    static_cast<unsigned long long>(totalWritten),
                    static_cast<unsigned long long>(dbSizeKb),
                    static_cast<unsigned long long>(dimQuadsSample));
        db.Close();
    }

    const auto tEnd = std::chrono::steady_clock::now();
    const double totalSec = std::chrono::duration<double>(tEnd - tStart).count();
    std::printf("[BedrockLOD-Seeder] Done in %.2f s!\n", totalSec);
    return 0;
}
