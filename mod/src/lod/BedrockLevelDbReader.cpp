#include "lod/BedrockLevelDbReader.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#include <miniz.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <set>
#include <thread>

namespace bedrocklod::lod {
namespace {

constexpr uint64_t kLevelDbTableMagic = 0xDB4775248B80FB57ull;
constexpr size_t   kLevelDbFooterSize = 48u;
constexpr size_t   kLevelDbLogBlockSz = 32768u;
constexpr size_t   kLevelDbLogHdrSz   = 7u;

// Win32 live-safe file read (FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE)
bool ReadFileShared(const std::filesystem::path& p, std::vector<uint8_t>& out) {
    HANDLE h = ::CreateFileW(
        p.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr
    );
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    if (!::GetFileSizeEx(h, &sz) || sz.QuadPart <= 0 || sz.QuadPart > (512ll * 1024ll * 1024ll)) {
        ::CloseHandle(h);
        return false;
    }
    out.resize(static_cast<size_t>(sz.QuadPart));
    size_t total = 0u;
    while (total < out.size()) {
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(out.size() - total, 16u * 1024u * 1024u));
        DWORD got = 0u;
        if (!::ReadFile(h, out.data() + total, chunk, &got, nullptr) || got == 0u) break;
        total += got;
    }
    ::CloseHandle(h);
    out.resize(total);
    return !out.empty();
}

bool ReadFileRangeWithHandle(HANDLE h, uint64_t offset, uint32_t length, std::vector<uint8_t>& out) {
    if (h == INVALID_HANDLE_VALUE) return false;
    if (length == 0u) { out.clear(); return true; }
    LARGE_INTEGER li{};
    li.QuadPart = static_cast<LONGLONG>(offset);
    if (!::SetFilePointerEx(h, li, nullptr, FILE_BEGIN)) return false;
    out.resize(length);
    DWORD got = 0u;
    const BOOL ok = ::ReadFile(h, out.data(), length, &got, nullptr);
    return ok && got >= length;
}

bool DecompressLevelDbBlock(const uint8_t* raw, size_t blockSizeWithTrailer, std::vector<uint8_t>& out);

std::atomic<uint64_t> g_NextReaderEpoch{ 1ull };

struct ThreadBlockCache {
    struct Entry {
        uint64_t             tag      = 0xFFFFFFFFFFFFFFFFull;
        std::vector<uint8_t> decomp;
        uint64_t             lruTick  = 0ull;
    };
    static constexpr size_t kSlots = 64u;
    Entry        entries[kSlots]{};
    uint64_t     tick = 0ull;
    uint64_t     cachedEpoch = 0ull;
    std::unordered_map<uint32_t, HANDLE> handles;

    void ClearHandles() {
        for (auto& [_, h] : handles) {
            if (h != INVALID_HANDLE_VALUE) ::CloseHandle(h);
        }
        handles.clear();
        for (auto& e : entries) { e.tag = 0xFFFFFFFFFFFFFFFFull; e.decomp.clear(); }
        cachedEpoch = 0ull;
    }

    ~ThreadBlockCache() { ClearHandles(); }

    const std::vector<uint8_t>* GetDecompressedBlock(uint64_t readerEpoch, uint32_t fileIdx, const std::filesystem::path& path, uint64_t blockOff, uint32_t blockSz) {
        if (cachedEpoch != readerEpoch) {
            ClearHandles();
            cachedEpoch = readerEpoch;
        }
        const uint64_t tag = (static_cast<uint64_t>(fileIdx) << 40u) ^ blockOff;
        for (size_t i = 0u; i < kSlots; ++i) {
            if (entries[i].tag == tag && !entries[i].decomp.empty()) {
                entries[i].lruTick = ++tick;
                return &entries[i].decomp;
            }
        }
        HANDLE h = INVALID_HANDLE_VALUE;
        auto hit = handles.find(fileIdx);
        if (hit != handles.end()) {
            h = hit->second;
        } else {
            h = ::CreateFileW(
                path.c_str(), GENERIC_READ,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr
            );
            if (h == INVALID_HANDLE_VALUE) {
                return nullptr;
            }
            if (handles.size() >= 64u) {
                auto first = handles.begin();
                if (first->second != INVALID_HANDLE_VALUE) ::CloseHandle(first->second);
                handles.erase(first);
            }
            handles[fileIdx] = h;
        }
        std::vector<uint8_t> rawBlock;
        if (!ReadFileRangeWithHandle(h, blockOff, blockSz + 5u, rawBlock)) return nullptr;
        size_t victim = 0u;
        for (size_t i = 1u; i < kSlots; ++i) {
            if (entries[i].lruTick < entries[victim].lruTick) victim = i;
        }
        if (!DecompressLevelDbBlock(rawBlock.data(), rawBlock.size(), entries[victim].decomp)) {
            entries[victim].tag = 0xFFFFFFFFFFFFFFFFull;
            return nullptr;
        }
        entries[victim].tag     = tag;
        entries[victim].lruTick = ++tick;
        return &entries[victim].decomp;
    }
};

thread_local ThreadBlockCache g_TlsBlockCache;

inline uint32_t ReadU32LE(const uint8_t* p) noexcept {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8u) |
           (static_cast<uint32_t>(p[2]) << 16u) |
           (static_cast<uint32_t>(p[3]) << 24u);
}

inline int32_t ReadI32LE(const uint8_t* p) noexcept {
    return static_cast<int32_t>(ReadU32LE(p));
}

inline uint16_t ReadU16LE(const uint8_t* p) noexcept {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8u);
}

inline uint64_t ReadU64LE(const uint8_t* p) noexcept {
    return static_cast<uint64_t>(ReadU32LE(p)) | (static_cast<uint64_t>(ReadU32LE(p + 4u)) << 32u);
}

bool DecodeVarint64(const uint8_t*& p, const uint8_t* end, uint64_t& out) noexcept {
    uint64_t res = 0ull;
    unsigned shift = 0u;
    while (p < end && shift < 64u) {
        const uint8_t b = *p++;
        res |= static_cast<uint64_t>(b & 0x7Fu) << shift;
        if ((b & 0x80u) == 0u) { out = res; return true; }
        shift += 7u;
    }
    return false;
}

bool DecodeVarint32(const uint8_t*& p, const uint8_t* end, uint32_t& out) noexcept {
    uint64_t v = 0ull;
    if (!DecodeVarint64(p, end, v) || v > 0xFFFFFFFFull) return false;
    out = static_cast<uint32_t>(v);
    return true;
}

// Decompresses a LevelDB SSTable block (supporting Mojang's 0x00 raw, 0x02 Zlib, 0x04 raw Deflate)
bool DecompressLevelDbBlock(const uint8_t* raw, size_t blockSizeWithTrailer, std::vector<uint8_t>& out) {
    if (blockSizeWithTrailer < 5u) return false;
    const size_t payloadLen = blockSizeWithTrailer - 5u;
    const uint8_t compType  = raw[payloadLen];
    if (compType == 0x00u) {
        out.assign(raw, raw + payloadLen);
        return true;
    }
    if (compType == 0x02u || compType == 0x04u) {
        const int flags = (compType == 0x02u) ? TINFL_FLAG_PARSE_ZLIB_HEADER : 0;
        size_t outLen = 0u;
        void* buf = tinfl_decompress_mem_to_heap(raw, payloadLen, &outLen, flags);
        if (buf == nullptr) {
            // Retry with opposite header flag in case a third-party converter wrote Zlib under 0x04 or vice versa
            buf = tinfl_decompress_mem_to_heap(raw, payloadLen, &outLen, flags ^ TINFL_FLAG_PARSE_ZLIB_HEADER);
        }
        if (buf == nullptr) return false;
        out.assign(static_cast<const uint8_t*>(buf), static_cast<const uint8_t*>(buf) + outLen);
        mz_free(buf);
        return true;
    }
    return false;
}

// Parses a LevelDB log file (MANIFEST-* or *.log) into logical records
void ReadLevelDbLogRecords(const std::vector<uint8_t>& fileBytes, const std::function<void(const std::vector<uint8_t>&)>& onRecord) {
    std::vector<uint8_t> frag;
    size_t blockStart = 0u;
    while (blockStart < fileBytes.size()) {
        const size_t blockEnd = std::min(blockStart + kLevelDbLogBlockSz, fileBytes.size());
        size_t pos = blockStart;
        while (pos + kLevelDbLogHdrSz <= blockEnd) {
            const uint16_t recLen = ReadU16LE(fileBytes.data() + pos + 4u);
            const uint8_t  recType = fileBytes[pos + 6u];
            if (recType == 0u && recLen == 0u) break; // zero padding at end of 32 KiB block
            pos += kLevelDbLogHdrSz;
            if (pos + recLen > blockEnd) break;
            const uint8_t* payload = fileBytes.data() + pos;
            pos += recLen;
            if (recType == 1u) { // FULL
                frag.assign(payload, payload + recLen);
                onRecord(frag);
                frag.clear();
            } else if (recType == 2u) { // FIRST
                frag.assign(payload, payload + recLen);
            } else if (recType == 3u) { // MIDDLE
                frag.insert(frag.end(), payload, payload + recLen);
            } else if (recType == 4u) { // LAST
                frag.insert(frag.end(), payload, payload + recLen);
                onRecord(frag);
                frag.clear();
            }
        }
        blockStart += kLevelDbLogBlockSz;
    }
}

// Iterates entries in a decompressed LevelDB Data/Index Block
void ForEachBlockEntry(
    const std::vector<uint8_t>& block,
    const std::function<void(const std::string& key, uint32_t valOff, uint32_t valLen)>& fn
) {
    if (block.size() < 4u) return;
    const uint32_t numRestarts = ReadU32LE(block.data() + block.size() - 4u);
    const size_t restartBytes  = static_cast<size_t>(numRestarts) * 4u + 4u;
    if (restartBytes > block.size()) return;
    const uint8_t* p   = block.data();
    const uint8_t* end = block.data() + (block.size() - restartBytes);

    std::string curKey;
    while (p < end) {
        uint32_t shared = 0u, nonShared = 0u, valLen = 0u;
        if (!DecodeVarint32(p, end, shared) ||
            !DecodeVarint32(p, end, nonShared) ||
            !DecodeVarint32(p, end, valLen)) {
            break;
        }
        if (shared > curKey.size() || static_cast<size_t>(end - p) < static_cast<size_t>(nonShared) + valLen) {
            break;
        }
        curKey.resize(shared);
        curKey.append(reinterpret_cast<const char*>(p), nonShared);
        p += nonShared;
        const uint32_t valOff = static_cast<uint32_t>(p - block.data());
        p += valLen;
        fn(curKey, valOff, valLen);
    }
}

// Minimal Little-Endian NBT skipper/reader for Bedrock SubChunk block palettes
bool SkipNbtPayload(uint8_t tagType, const uint8_t*& p, const uint8_t* end) noexcept {
    auto need = [&](size_t n) noexcept -> bool { return static_cast<size_t>(end - p) >= n; };
    switch (tagType) {
    case 0u: return true;
    case 1u: if (!need(1u)) return false; p += 1u; return true;
    case 2u: if (!need(2u)) return false; p += 2u; return true;
    case 3u: case 5u: if (!need(4u)) return false; p += 4u; return true;
    case 4u: case 6u: if (!need(8u)) return false; p += 8u; return true;
    case 7u: {
        if (!need(4u)) return false;
        const uint32_t n = ReadU32LE(p); p += 4u;
        if (!need(n)) return false; p += n; return true;
    }
    case 8u: {
        if (!need(2u)) return false;
        const uint16_t n = ReadU16LE(p); p += 2u;
        if (!need(n)) return false; p += n; return true;
    }
    case 9u: {
        if (!need(5u)) return false;
        const uint8_t elemType = *p++;
        const uint32_t cnt = ReadU32LE(p); p += 4u;
        if (cnt > 65536u) return false;
        for (uint32_t i = 0u; i < cnt; ++i) {
            if (!SkipNbtPayload(elemType, p, end)) return false;
        }
        return true;
    }
    case 10u: {
        while (p < end) {
            const uint8_t t = *p++;
            if (t == 0u) return true;
            if (!need(2u)) return false;
            const uint16_t nameLen = ReadU16LE(p); p += 2u;
            if (!need(nameLen)) return false;
            p += nameLen;
            if (!SkipNbtPayload(t, p, end)) return false;
        }
        return false;
    }
    case 11u: {
        if (!need(4u)) return false;
        const uint32_t n = ReadU32LE(p); p += 4u;
        if (n > 65536u || !need(static_cast<size_t>(n) * 4u)) return false;
        p += static_cast<size_t>(n) * 4u; return true;
    }
    case 12u: {
        if (!need(4u)) return false;
        const uint32_t n = ReadU32LE(p); p += 4u;
        if (n > 65536u || !need(static_cast<size_t>(n) * 8u)) return false;
        p += static_cast<size_t>(n) * 8u; return true;
    }
    default: return false;
    }
}

bool ReadBlockStatesCompound(const uint8_t*& p, const uint8_t* end, core::BlockPaletteState& st) {
    auto need = [&](size_t n) noexcept -> bool { return static_cast<size_t>(end - p) >= n; };
    while (p < end) {
        const uint8_t t = *p++;
        if (t == 0u) return true; // TAG_End
        if (!need(2u)) return false;
        const uint16_t kLen = ReadU16LE(p); p += 2u;
        if (!need(kLen)) return false;
        const std::string_view key(reinterpret_cast<const char*>(p), kLen);
        p += kLen;

        if ((t == 1u || t == 3u) && (key == "lit" || key == "lit_bit")) {
            const int32_t v = (t == 1u) ? (need(1u) ? static_cast<int32_t>(*p++) : -1)
                                        : (need(4u) ? (p += 4u, ReadI32LE(p - 4u)) : -1);
            if (v < 0) return false;
            st.hasLit = true;
            st.lit    = (v != 0);
        } else if ((t == 1u || t == 3u) && key == "extinguished") {
            const int32_t v = (t == 1u) ? (need(1u) ? static_cast<int32_t>(*p++) : -1)
                                        : (need(4u) ? (p += 4u, ReadI32LE(p - 4u)) : -1);
            if (v < 0) return false;
            st.hasLit = true;
            st.lit    = (v == 0);
        } else if ((t == 1u || t == 3u) && key == "height") {
            const int32_t v = (t == 1u) ? (need(1u) ? static_cast<int32_t>(*p++) : -1)
                                        : (need(4u) ? (p += 4u, ReadI32LE(p - 4u)) : -1);
            if (v < 0) return false;
            st.snowHeight = static_cast<int8_t>(std::clamp(v, 0, 15));
        } else if (t == 8u && key == "color") {
            if (!need(2u)) return false;
            const uint16_t vLen = ReadU16LE(p); p += 2u;
            if (!need(vLen)) return false;
            st.colorState.assign(reinterpret_cast<const char*>(p), vLen);
            p += vLen;
        } else if (t == 8u && (key == "wood_type" || key == "old_leaf_type" || key == "new_leaf_type" ||
                               key == "old_log_type" || key == "new_log_type" || key == "stone_type" ||
                               key == "sand_type" || key == "prismarine_block_type")) {
            if (!need(2u)) return false;
            const uint16_t vLen = ReadU16LE(p); p += 2u;
            if (!need(vLen)) return false;
            st.variantState.assign(reinterpret_cast<const char*>(p), vLen);
            p += vLen;
        } else {
            if (!SkipNbtPayload(t, p, end)) return false;
        }
    }
    return false;
}

bool ReadBlockPaletteNbtEntry(const uint8_t*& p, const uint8_t* end, std::string& outName, core::BlockPaletteState& outState) {
    outName.clear();
    outState = {};
    if (p >= end || *p++ != 10u) return false; // TAG_Compound
    if (static_cast<size_t>(end - p) < 2u) return false;
    const uint16_t rootNameLen = ReadU16LE(p); p += 2u;
    if (static_cast<size_t>(end - p) < rootNameLen) return false;
    p += rootNameLen;

    while (p < end) {
        const uint8_t t = *p++;
        if (t == 0u) return true; // TAG_End
        if (static_cast<size_t>(end - p) < 2u) return false;
        const uint16_t nLen = ReadU16LE(p); p += 2u;
        if (static_cast<size_t>(end - p) < nLen) return false;
        const std::string_view key(reinterpret_cast<const char*>(p), nLen);
        p += nLen;
        if (t == 8u && key == "name") {
            if (static_cast<size_t>(end - p) < 2u) return false;
            const uint16_t vLen = ReadU16LE(p); p += 2u;
            if (static_cast<size_t>(end - p) < vLen) return false;
            outName.assign(reinterpret_cast<const char*>(p), vLen);
            p += vLen;
        } else if (t == 10u && key == "states") {
            if (!ReadBlockStatesCompound(p, end, outState)) return false;
        } else if (t == 2u && key == "val") {
            if (static_cast<size_t>(end - p) < 2u) return false;
            outState.legacyVal = static_cast<int16_t>(ReadU16LE(p));
            p += 2u;
        } else {
            if (!SkipNbtPayload(t, p, end)) return false;
        }
    }
    return false;
}

bool ParsePalettedBlockLayer(
    const uint8_t*&                 p,
    const uint8_t*                  end,
    std::vector<uint16_t>&          outIndices,
    std::vector<core::BlockVisual>& outPalette,
    bool                            isWaterLayer
) {
    if (p >= end) return false;
    const uint8_t header = *p++;
    const bool isRuntime = (header & 1u) != 0u;
    const uint8_t bpb    = header >> 1u;

    outIndices.assign(4096u, 0u);
    outPalette.clear();

    if (bpb > 16u) return false;
    if (bpb > 0u) {
        const uint32_t blocksPerWord = 32u / bpb;
        const uint32_t wordCount     = (4096u + blocksPerWord - 1u) / blocksPerWord;
        const size_t   wordBytes     = static_cast<size_t>(wordCount) * 4u;
        if (static_cast<size_t>(end - p) < wordBytes) return false;
        const uint32_t mask = (1u << bpb) - 1u;
        uint32_t bi = 0u;
        for (uint32_t w = 0u; w < wordCount && bi < 4096u; ++w) {
            const uint32_t word = ReadU32LE(p + static_cast<size_t>(w) * 4u);
            for (uint32_t k = 0u; k < blocksPerWord && bi < 4096u; ++k, ++bi) {
                outIndices[bi] = static_cast<uint16_t>((word >> (k * bpb)) & mask);
            }
        }
        p += wordBytes;
    }

    uint32_t paletteSize = 1u;
    if (bpb > 0u) {
        if (static_cast<size_t>(end - p) < 4u) return false;
        paletteSize = ReadU32LE(p);
        p += 4u;
    }
    if (paletteSize == 0u || paletteSize > 4096u) return false;

    outPalette.resize(paletteSize);
    if (isRuntime) {
        // Runtime varint IDs (zigzag-encoded network runtime IDs; air = 0, preserve non-zero solid presence cleanly)
        for (uint32_t i = 0u; i < paletteSize; ++i) {
            uint32_t rawVar = 0u;
            if (!DecodeVarint32(p, end, rawVar)) return false;
            const int32_t runtimeId = static_cast<int32_t>((rawVar >> 1u) ^ -static_cast<int32_t>(rawVar & 1u));
            outPalette[i] = (!isWaterLayer && runtimeId > 0)
                ? core::BlockVisual{ 136, 134, 128, static_cast<uint8_t>(kSpanFlagSolid), 0u, 0u, 0u, 0u }
                : core::BlockVisual{};
        }
        return true;
    }

    std::string bName;
    core::BlockPaletteState bState;
    for (uint32_t i = 0u; i < paletteSize; ++i) {
        if (!ReadBlockPaletteNbtEntry(p, end, bName, bState)) return false;
        if (isWaterLayer) {
            outPalette[i] = (bName == "minecraft:water" || bName == "minecraft:flowing_water" || bName == "water")
                ? core::BlockVisual{ 60, 118, 224, static_cast<uint8_t>(kSpanFlagWater), 3u, 0u, 0u, 0u }
                : core::BlockVisual{};
        } else {
            outPalette[i] = core::ClassifyBlockName(bName, &bState);
        }
    }
    return true;
}

bool ParseBedrockChunkKey(
    const uint8_t* key,
    size_t         len,
    int32_t&       outDim,
    int32_t&       outCx,
    int32_t&       outCz,
    uint8_t&       outTag,
    int8_t&        outSubY
) noexcept {
    // Bedrock chunk keys:
    //   Overworld: [cx:4][cz:4][tag:1] (len=9) or [cx:4][cz:4][0x2F:1][subY:1] (len=10)
    //   Nether/End: [cx:4][cz:4][dim:4][tag:1] (len=13) or [cx:4][cz:4][dim:4][0x2F:1][subY:1] (len=14)
    if (len == 9u) {
        outCx = ReadI32LE(key);
        outCz = ReadI32LE(key + 4u);
        outDim = 0;
        outTag = key[8u];
        outSubY = 0;
        return (outTag == 0x2Bu || outTag == 0x36u);
    }
    if (len == 10u && key[8u] == 0x2Fu) {
        outCx = ReadI32LE(key);
        outCz = ReadI32LE(key + 4u);
        outDim = 0;
        outTag = 0x2Fu;
        outSubY = static_cast<int8_t>(key[9u]);
        return (outSubY >= -8 && outSubY <= 24);
    }
    if (len == 13u) {
        const int32_t dim = ReadI32LE(key + 8u);
        if (dim == 1 || dim == 2) {
            outCx = ReadI32LE(key);
            outCz = ReadI32LE(key + 4u);
            outDim = dim;
            outTag = key[12u];
            outSubY = 0;
            return (outTag == 0x2Bu || outTag == 0x36u);
        }
    }
    if (len == 14u && key[12u] == 0x2Fu) {
        const int32_t dim = ReadI32LE(key + 8u);
        if (dim == 1 || dim == 2) {
            outCx = ReadI32LE(key);
            outCz = ReadI32LE(key + 4u);
            outDim = dim;
            outTag = 0x2Fu;
            outSubY = static_cast<int8_t>(key[13u]);
            return (outSubY >= -8 && outSubY <= 24);
        }
    }
    return false;
}

} // namespace

bool DecodeBedrockSubChunk(int8_t subY, const uint8_t* data, size_t len, DecodedSubChunk& out) {
    if (data == nullptr || len < 3u) return false;
    const uint8_t version = data[0u];
    const uint8_t* p   = data + 1u;
    const uint8_t* end = data + len;

    uint8_t storageCount = 1u;
    if (version == 8u) {
        storageCount = *p++;
    } else if (version == 9u) {
        if (len < 4u) return false;
        storageCount = *p++;
        const int8_t encSubY = static_cast<int8_t>(*p++);
        subY = encSubY;
    } else if (version == 1u) {
        storageCount = 1u;
    } else {
        return false;
    }
    if (storageCount == 0u || storageCount > 4u) return false;

    out.subY = subY;
    if (!ParsePalettedBlockLayer(p, end, out.blocks, out.palette, false)) {
        return false;
    }
    out.waterMask.clear();
    if (storageCount >= 2u && p < end) {
        std::vector<uint16_t> layer1Idx;
        std::vector<core::BlockVisual> layer1Pal;
        if (ParsePalettedBlockLayer(p, end, layer1Idx, layer1Pal, true)) {
            bool anyWater = false;
            for (const auto& bv : layer1Pal) {
                if ((bv.flags & kSpanFlagWater) != 0u) { anyWater = true; break; }
            }
            if (anyWater) {
                out.waterMask.resize(4096u, 0u);
                for (size_t i = 0u; i < 4096u; ++i) {
                    const uint16_t idx = layer1Idx[i];
                    if (idx < layer1Pal.size() && (layer1Pal[idx].flags & kSpanFlagWater) != 0u) {
                        out.waterMask[i] = 1u;
                    }
                }
            }
        }
    }
    return true;
}

bool DecodeBedrockData3D(const uint8_t* data, size_t len, uint16_t outBiomes2d[256]) {
    if (data == nullptr || len < 514u) return false;
    // First 512 bytes: 16x16 uint16_t heightmap (biased +64 in 1.18+ Overworld)
    uint16_t hmap[256]{};
    for (size_t i = 0u; i < 256u; ++i) {
        hmap[i] = ReadU16LE(data + i * 2u);
    }

    const uint8_t* p   = data + 512u;
    const uint8_t* end = data + len;

    // Decode 3D paletted biome subchunks (up to 24 subchunks covering Y=-64..319)
    std::vector<std::vector<uint16_t>> subBiomes;
    while (p < end && subBiomes.size() < 24u) {
        const uint8_t hdr = *p++;
        if (hdr == 0xFFu) {
            if (!subBiomes.empty()) subBiomes.push_back(subBiomes.back());
            else subBiomes.emplace_back(4096u, 1u);
            continue;
        }
        const uint8_t bpb = hdr >> 1u;
        if (bpb > 16u) break;
        std::vector<uint16_t> idx(4096u, 0u);
        if (bpb > 0u) {
            const uint32_t perWord = 32u / bpb;
            const uint32_t words   = (4096u + perWord - 1u) / perWord;
            const size_t   bytes   = static_cast<size_t>(words) * 4u;
            if (static_cast<size_t>(end - p) < bytes) break;
            const uint32_t mask = (1u << bpb) - 1u;
            uint32_t bi = 0u;
            for (uint32_t w = 0u; w < words && bi < 4096u; ++w) {
                const uint32_t word = ReadU32LE(p + static_cast<size_t>(w) * 4u);
                for (uint32_t k = 0u; k < perWord && bi < 4096u; ++k, ++bi) {
                    idx[bi] = static_cast<uint16_t>((word >> (k * bpb)) & mask);
                }
            }
            p += bytes;
        }
        uint32_t palLen = 1u;
        if (bpb > 0u) {
            if (static_cast<size_t>(end - p) < 4u) break;
            palLen = ReadU32LE(p); p += 4u;
        }
        if (palLen == 0u || palLen > 2048u || static_cast<size_t>(end - p) < static_cast<size_t>(palLen) * 4u) break;
        std::vector<uint16_t> pal(palLen);
        for (uint32_t i = 0u; i < palLen; ++i) {
            pal[i] = static_cast<uint16_t>(ReadU32LE(p) & 0xFFFFu);
            p += 4u;
        }
        std::vector<uint16_t> resolved(4096u, pal[0]);
        if (bpb > 0u) {
            for (size_t i = 0u; i < 4096u; ++i) {
                resolved[i] = (idx[i] < palLen) ? pal[idx[i]] : pal[0];
            }
        }
        subBiomes.push_back(std::move(resolved));
    }

    if (subBiomes.empty()) return false;
    for (int z = 0; z < 16; ++z) {
        for (int x = 0; x < 16; ++x) {
            const uint32_t hm = hmap[z * 16 + x];
            const size_t sIdx = std::min<size_t>(hm / 16u, subBiomes.size() - 1u);
            const uint32_t ly = hm & 15u;
            const uint32_t bIdx = (static_cast<uint32_t>(x) << 8u) | (static_cast<uint32_t>(z) << 4u) | ly;
            outBiomes2d[z * 16 + x] = subBiomes[sIdx][bIdx];
        }
    }
    return true;
}

std::string BedrockLevelDbReader::ReadWorldName(const std::filesystem::path& worldDir) {
    std::vector<uint8_t> bytes;
    if (ReadFileShared(worldDir / L"levelname.txt", bytes) && !bytes.empty()) {
        std::string s(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ')) s.pop_back();
        if (!s.empty()) return s;
    }
    return worldDir.filename().string();
}

bool BedrockLevelDbReader::ParseManifest(
    const std::filesystem::path& dbDir,
    std::vector<uint64_t>&       outLdbNums,
    std::vector<uint64_t>&       outLogNums
) {
    outLdbNums.clear();
    outLogNums.clear();

    std::vector<uint8_t> curBytes;
    if (!ReadFileShared(dbDir / L"CURRENT", curBytes) || curBytes.empty()) {
        return false;
    }
    std::string manifestName(reinterpret_cast<const char*>(curBytes.data()), curBytes.size());
    while (!manifestName.empty() && (manifestName.back() == '\r' || manifestName.back() == '\n' || manifestName.back() == ' ')) {
        manifestName.pop_back();
    }
    if (manifestName.empty()) return false;

    std::vector<uint8_t> manBytes;
    if (!ReadFileShared(dbDir / manifestName, manBytes) || manBytes.empty()) {
        return false;
    }

    std::set<uint64_t> liveTables;
    uint64_t activeLogNum = 0ull;
    uint64_t prevLogNum   = 0ull;

    ReadLevelDbLogRecords(manBytes, [&](const std::vector<uint8_t>& rec) {
        const uint8_t* p   = rec.data();
        const uint8_t* end = rec.data() + rec.size();
        while (p < end) {
            uint32_t tag = 0u;
            if (!DecodeVarint32(p, end, tag)) break;
            switch (tag) {
            case 1u: { // kComparator
                uint32_t slen = 0u;
                if (!DecodeVarint32(p, end, slen) || static_cast<size_t>(end - p) < slen) { p = end; break; }
                p += slen;
                break;
            }
            case 2u: { // kLogNumber
                uint64_t n = 0ull; if (!DecodeVarint64(p, end, n)) { p = end; break; }
                activeLogNum = n;
                break;
            }
            case 3u: case 4u: { // kNextFileNumber, kLastSequence
                uint64_t n = 0ull; if (!DecodeVarint64(p, end, n)) { p = end; break; }
                break;
            }
            case 5u: { // kCompactPointer: level + slice
                uint32_t lvl = 0u, slen = 0u;
                if (!DecodeVarint32(p, end, lvl) || !DecodeVarint32(p, end, slen) || static_cast<size_t>(end - p) < slen) { p = end; break; }
                p += slen;
                break;
            }
            case 6u: { // kDeletedFile: level + fileNum
                uint32_t lvl = 0u; uint64_t fnum = 0ull;
                if (!DecodeVarint32(p, end, lvl) || !DecodeVarint64(p, end, fnum)) { p = end; break; }
                liveTables.erase(fnum);
                break;
            }
            case 7u: { // kNewFile: level + fileNum + fileSize + smallest + largest
                uint32_t lvl = 0u, s1 = 0u, s2 = 0u; uint64_t fnum = 0ull, fsz = 0ull;
                if (!DecodeVarint32(p, end, lvl) || !DecodeVarint64(p, end, fnum) || !DecodeVarint64(p, end, fsz)) { p = end; break; }
                if (!DecodeVarint32(p, end, s1) || static_cast<size_t>(end - p) < s1) { p = end; break; }
                p += s1;
                if (!DecodeVarint32(p, end, s2) || static_cast<size_t>(end - p) < s2) { p = end; break; }
                p += s2;
                liveTables.insert(fnum);
                break;
            }
            case 9u: { // kPrevLogNumber
                uint64_t n = 0ull; if (!DecodeVarint64(p, end, n)) { p = end; break; }
                prevLogNum = n;
                break;
            }
            default:
                p = end;
                break;
            }
        }
    });

    outLdbNums.assign(liveTables.begin(), liveTables.end());
    if (prevLogNum > 0ull) outLogNums.push_back(prevLogNum);
    if (activeLogNum > 0ull && activeLogNum != prevLogNum) outLogNums.push_back(activeLogNum);
    return !outLdbNums.empty() || !outLogNums.empty();
}

void BedrockLevelDbReader::RecordKeyValue(
    const uint8_t* key,
    size_t         keyLen,
    uint64_t       seq,
    bool           isDel,
    uint32_t       fileIdx,
    uint64_t       blockOff,
    uint32_t       blockSz,
    uint32_t       valOff,
    uint32_t       valLen,
    const uint8_t* inlineVal
) {
    int32_t dim = 0, cx = 0, cz = 0;
    uint8_t tag = 0u;
    int8_t  subY = 0;
    if (!ParseBedrockChunkKey(key, keyLen, dim, cx, cz, tag, subY)) {
        return;
    }

    auto& entry = mChunkIndex[ChunkCoordKey{ dim, cx, cz }];
    ++mStats.totalChunkKeys;

    auto makeLoc = [&]() -> RecordLoc {
        RecordLoc loc{};
        loc.seq       = seq;
        loc.fileIdx   = fileIdx;
        loc.blockOff  = blockOff;
        loc.blockSz   = blockSz;
        loc.valOff    = valOff;
        loc.valLen    = valLen;
        loc.isDeleted = isDel;
        if (inlineVal != nullptr && !isDel) {
            loc.isInline = true;
            loc.blockOff = mInlineValues.size();
            mInlineValues.emplace_back(inlineVal, inlineVal + valLen);
        }
        return loc;
    };

    if (tag == 0x2Fu) {
        auto it = entry.subChunks.find(subY);
        if (it == entry.subChunks.end() || seq >= it->second.seq) {
            entry.subChunks[subY] = makeLoc();
        }
    } else if (tag == 0x2Bu) {
        if (!entry.data3dSeen || seq >= entry.data3d.seq) {
            entry.data3d     = makeLoc();
            entry.data3dSeen = true;
            entry.hasData3d  = !isDel;
        }
    } else if (tag == 0x36u && !isDel) {
        if (!entry.finalizedSeen || seq >= entry.finalizedSeq) {
            if (inlineVal != nullptr && valLen >= 4u) {
                entry.finalizedState = ReadI32LE(inlineVal);
                entry.finalizedSeq   = seq;
                entry.finalizedSeen  = true;
            } else if (inlineVal != nullptr && valLen >= 1u) {
                entry.finalizedState = static_cast<int32_t>(inlineVal[0]);
                entry.finalizedSeq   = seq;
                entry.finalizedSeen  = true;
            }
        }
    }
}

void BedrockLevelDbReader::IndexSstFile(uint32_t fileIdx) {
    std::vector<uint8_t> fileBytes;
    if (!ReadFileShared(mFiles[fileIdx].path, fileBytes) || fileBytes.size() < kLevelDbFooterSize) {
        return;
    }

    const uint8_t* footer = fileBytes.data() + (fileBytes.size() - kLevelDbFooterSize);
    if (ReadU64LE(footer + 40u) != kLevelDbTableMagic) {
        return;
    }
    const uint8_t* fp = footer;
    const uint8_t* fend = footer + 40u;
    uint64_t metaOff = 0ull, metaSz = 0ull, idxOff = 0ull, idxSz = 0ull;
    if (!DecodeVarint64(fp, fend, metaOff) || !DecodeVarint64(fp, fend, metaSz) ||
        !DecodeVarint64(fp, fend, idxOff)  || !DecodeVarint64(fp, fend, idxSz)) {
        return;
    }
    if (idxOff > fileBytes.size() || idxSz > fileBytes.size() - idxOff || 5u > fileBytes.size() - idxOff - idxSz) return;

    std::vector<uint8_t> indexBlock;
    if (!DecompressLevelDbBlock(fileBytes.data() + idxOff, static_cast<size_t>(idxSz) + 5u, indexBlock)) {
        ++mStats.corruptBlocksSkipped;
        return;
    }

    std::vector<std::pair<uint64_t, uint32_t>> dataBlocks;
    ForEachBlockEntry(indexBlock, [&](const std::string&, uint32_t valOff, uint32_t valLen) {
        const uint8_t* vp = indexBlock.data() + valOff;
        const uint8_t* vend = vp + valLen;
        uint64_t bOff = 0ull, bSz = 0ull;
        if (DecodeVarint64(vp, vend, bOff) && DecodeVarint64(vp, vend, bSz)) {
            if (bOff <= fileBytes.size() && bSz <= fileBytes.size() - bOff &&
                5u <= fileBytes.size() - bOff - bSz && bSz <= 0x7FFFFFFFu) {
                dataBlocks.emplace_back(bOff, static_cast<uint32_t>(bSz));
            }
        }
    });

    std::vector<uint8_t> dataBlock;
    for (const auto& [bOff, bSz] : dataBlocks) {
        if (!DecompressLevelDbBlock(fileBytes.data() + bOff, static_cast<size_t>(bSz) + 5u, dataBlock)) {
            ++mStats.corruptBlocksSkipped;
            continue;
        }
        ForEachBlockEntry(dataBlock, [&](const std::string& internalKey, uint32_t valOff, uint32_t valLen) {
            if (internalKey.size() <= 8u) return;
            const size_t userLen = internalKey.size() - 8u;
            const uint64_t tag64 = ReadU64LE(reinterpret_cast<const uint8_t*>(internalKey.data()) + userLen);
            const uint8_t  vType = static_cast<uint8_t>(tag64 & 0xFFu);
            const uint64_t seq   = tag64 >> 8u;
            const bool     isDel = (vType == 0u);
            const uint8_t* keyPtr = reinterpret_cast<const uint8_t*>(internalKey.data());
            // For FinalizedState (1-4 bytes), read inline immediately so we don't re-open block later
            const bool isFinalized = ((userLen == 9u && keyPtr[8u] == 0x36u) || (userLen == 13u && keyPtr[12u] == 0x36u));
            const uint8_t* inlPtr = isFinalized ? (dataBlock.data() + valOff) : nullptr;
            RecordKeyValue(keyPtr, userLen, seq, isDel, fileIdx, bOff, bSz, valOff, valLen, inlPtr);
        });
    }
}

void BedrockLevelDbReader::IndexWalFile(uint32_t fileIdx) {
    std::vector<uint8_t> walBytes;
    if (!ReadFileShared(mFiles[fileIdx].path, walBytes) || walBytes.empty()) return;

    ReadLevelDbLogRecords(walBytes, [&](const std::vector<uint8_t>& rec) {
        if (rec.size() < 12u) return;
        uint64_t seq = ReadU64LE(rec.data());
        const uint32_t count = ReadU32LE(rec.data() + 8u);
        const uint8_t* p = rec.data() + 12u;
        const uint8_t* end = rec.data() + rec.size();
        for (uint32_t i = 0u; i < count && p < end; ++i, ++seq) {
            const uint8_t vType = *p++;
            uint32_t kLen = 0u;
            if (!DecodeVarint32(p, end, kLen) || static_cast<size_t>(end - p) < kLen) break;
            const uint8_t* kPtr = p;
            p += kLen;
            if (vType == 1u) { // Put
                uint32_t vLen = 0u;
                if (!DecodeVarint32(p, end, vLen) || static_cast<size_t>(end - p) < vLen) break;
                const uint8_t* vPtr = p;
                p += vLen;
                RecordKeyValue(kPtr, kLen, seq, false, fileIdx, 0ull, 0u, 0u, vLen, vPtr);
            } else if (vType == 0u) { // Deletion
                RecordKeyValue(kPtr, kLen, seq, true, fileIdx, 0ull, 0u, 0u, 0u, nullptr);
            } else {
                break;
            }
        }
    });
}

BedrockLevelDbReader::~BedrockLevelDbReader() {
    if (mReaderEpoch != 0ull && g_TlsBlockCache.cachedEpoch == mReaderEpoch) {
        g_TlsBlockCache.ClearHandles();
    }
}

bool BedrockLevelDbReader::OpenReadOnly(const std::filesystem::path& worldDir) {
    if (mReaderEpoch != 0ull && g_TlsBlockCache.cachedEpoch == mReaderEpoch) {
        g_TlsBlockCache.ClearHandles();
    }
    mReaderEpoch = g_NextReaderEpoch.fetch_add(1ull, std::memory_order_relaxed);
    mWorldDir = worldDir;
    mDbDir    = worldDir / L"db";
    mStats    = {};
    mFiles.clear();
    mInlineValues.clear();
    mChunkIndex.clear();
    mChunkList.clear();

    std::error_code ec;
    if (!std::filesystem::is_directory(mDbDir, ec)) return false;

    mStats.worldName = ReadWorldName(worldDir);
    mStats.worldKey  = worldDir.filename().string();

    std::vector<uint64_t> ldbNums, logNums;
    const bool manifestOk = ParseManifest(mDbDir, ldbNums, logNums);

    if (manifestOk) {
        for (uint64_t num : ldbNums) {
            char nameBuf[32]{};
            std::snprintf(nameBuf, sizeof(nameBuf), "%06llu.ldb", static_cast<unsigned long long>(num));
            auto p = mDbDir / nameBuf;
            if (!std::filesystem::is_regular_file(p, ec)) {
                std::snprintf(nameBuf, sizeof(nameBuf), "%06llu.sst", static_cast<unsigned long long>(num));
                p = mDbDir / nameBuf;
            }
            if (std::filesystem::is_regular_file(p, ec)) {
                mFiles.push_back(SstFileInfo{ num, p, false });
                ++mStats.liveSstFiles;
            }
        }
        std::set<std::string> addedLogs;
        for (uint64_t num : logNums) {
            char nameBuf[32]{};
            std::snprintf(nameBuf, sizeof(nameBuf), "%06llu.log", static_cast<unsigned long long>(num));
            auto p = mDbDir / nameBuf;
            if (std::filesystem::is_regular_file(p, ec)) {
                mFiles.push_back(SstFileInfo{ num, p, true });
                addedLogs.insert(p.filename().string());
                ++mStats.walFiles;
            }
        }
        // Also overlay any newer .log WAL files present in db/ not yet flushed into MANIFEST
        std::vector<std::filesystem::path> extraLogs;
        for (const auto& e : std::filesystem::directory_iterator(mDbDir, ec)) {
            if (!e.is_regular_file(ec)) continue;
            if (e.path().extension() == ".log") {
                const auto fname = e.path().filename().string();
                if (addedLogs.find(fname) == addedLogs.end()) {
                    extraLogs.push_back(e.path());
                }
            }
        }
        std::sort(extraLogs.begin(), extraLogs.end());
        for (const auto& lp : extraLogs) {
            mFiles.push_back(SstFileInfo{ 0ull, lp, true });
            ++mStats.walFiles;
        }
    } else {
        // Fallback: enumerate all .ldb / .log files directly
        for (const auto& e : std::filesystem::directory_iterator(mDbDir, ec)) {
            if (!e.is_regular_file(ec)) continue;
            const auto ext = e.path().extension().string();
            if (ext == ".ldb" || ext == ".sst") {
                mFiles.push_back(SstFileInfo{ 0ull, e.path(), false });
                ++mStats.liveSstFiles;
            } else if (ext == ".log") {
                mFiles.push_back(SstFileInfo{ 0ull, e.path(), true });
                ++mStats.walFiles;
            }
        }
    }

    for (uint32_t i = 0u; i < static_cast<uint32_t>(mFiles.size()); ++i) {
        if (mFiles[i].isWal) IndexWalFile(i);
        else                 IndexSstFile(i);
    }

    mChunkList.reserve(mChunkIndex.size());
    for (const auto& [ck, idx] : mChunkIndex) {
        if (!idx.subChunks.empty() && idx.finalizedState >= 2) {
            mChunkList.push_back(ck);
        }
    }
    // Sort by (dim, cx, cz) for cache-friendly section batching
    std::sort(mChunkList.begin(), mChunkList.end(), [](const ChunkCoordKey& a, const ChunkCoordKey& b) {
        if (a.dim != b.dim) return a.dim < b.dim;
        if ((a.cx >> 2) != (b.cx >> 2)) return (a.cx >> 2) < (b.cx >> 2);
        if ((a.cz >> 2) != (b.cz >> 2)) return (a.cz >> 2) < (b.cz >> 2);
        if (a.cx != b.cx) return a.cx < b.cx;
        return a.cz < b.cz;
    });
    return true;
}

bool BedrockLevelDbReader::ReadRecordBytes(const RecordLoc& loc, std::vector<uint8_t>& out) const {
    if (loc.isDeleted) return false;
    if (loc.isInline) {
        if (loc.blockOff >= mInlineValues.size()) return false;
        out = mInlineValues[static_cast<size_t>(loc.blockOff)];
        return true;
    }
    if (loc.fileIdx >= mFiles.size()) return false;
    const auto* decomp = g_TlsBlockCache.GetDecompressedBlock(mReaderEpoch, loc.fileIdx, mFiles[loc.fileIdx].path, loc.blockOff, loc.blockSz);
    if (decomp == nullptr) return false;
    if (static_cast<size_t>(loc.valOff) + loc.valLen > decomp->size()) return false;
    out.assign(decomp->begin() + loc.valOff, decomp->begin() + loc.valOff + loc.valLen);
    return true;
}

bool BedrockLevelDbReader::ReadChunk(int32_t dim, int32_t cx, int32_t cz, DecodedChunk& outChunk) const {
    auto it = mChunkIndex.find(ChunkCoordKey{ dim, cx, cz });
    if (it == mChunkIndex.end()) return false;
    const auto& entry = it->second;

    outChunk = {};
    outChunk.cx          = cx;
    outChunk.cz          = cz;
    outChunk.dimensionId = dim;
    outChunk.finalized   = entry.finalizedState;
    for (uint16_t& b : outChunk.biomes2d) b = 1u; // Plains default

    std::vector<uint8_t> recBuf;
    if (entry.hasData3d && ReadRecordBytes(entry.data3d, recBuf)) {
        outChunk.hasBiomes = DecodeBedrockData3D(recBuf.data(), recBuf.size(), outChunk.biomes2d);
    }

    outChunk.subChunks.reserve(entry.subChunks.size());
    for (const auto& [subY, loc] : entry.subChunks) {
        if (loc.isDeleted) continue;
        if (!ReadRecordBytes(loc, recBuf)) continue;
        DecodedSubChunk sc{};
        if (DecodeBedrockSubChunk(subY, recBuf.data(), recBuf.size(), sc)) {
            outChunk.subChunks.push_back(std::move(sc));
        }
    }
    std::sort(outChunk.subChunks.begin(), outChunk.subChunks.end(), [](const DecodedSubChunk& a, const DecodedSubChunk& b) {
        return a.subY < b.subY;
    });
    return !outChunk.subChunks.empty();
}

uint32_t BedrockLevelDbReader::StreamAllChunks(
    int32_t                                    filterDim,
    uint32_t                                   numThreads,
    const std::function<void(DecodedChunk&&)>& onChunk
) const {
    std::vector<ChunkCoordKey> work;
    work.reserve(mChunkList.size());
    for (const auto& ck : mChunkList) {
        if (filterDim < 0 || ck.dim == filterDim) work.push_back(ck);
    }
    if (work.empty()) return 0u;

    const uint32_t threads = std::clamp(numThreads == 0u ? std::thread::hardware_concurrency() : numThreads, 1u, 16u);
    std::atomic<size_t> cursor{ 0u };
    std::atomic<uint32_t> decodedCount{ 0u };

    auto worker = [&]() {
        while (true) {
            const size_t i = cursor.fetch_add(1u, std::memory_order_relaxed);
            if (i >= work.size()) break;
            DecodedChunk ch{};
            if (ReadChunk(work[i].dim, work[i].cx, work[i].cz, ch)) {
                decodedCount.fetch_add(1u, std::memory_order_relaxed);
                onChunk(std::move(ch));
            }
        }
    };

    if (threads == 1u) {
        worker();
    } else {
        std::vector<std::thread> pool;
        pool.reserve(threads);
        for (uint32_t t = 0u; t < threads; ++t) pool.emplace_back(worker);
        for (auto& th : pool) th.join();
    }
    return decodedCount.load(std::memory_order_relaxed);
}

} // namespace bedrocklod::lod
