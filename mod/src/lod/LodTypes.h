#pragma once

#include <cstdint>
#include <vector>

namespace bedrocklod::lod {

inline constexpr uint32_t kSectionGridDim  = 64u;
inline constexpr uint32_t kSectionColumns  = kSectionGridDim * kSectionGridDim; // 4096 columns
inline constexpr uint32_t kMaxDetailLevel  = 6u;                                // DL 0..6
inline constexpr int32_t  kWorldMinY       = -64;

inline constexpr uint32_t kSpanFlagSolid       = 1u << 0;
inline constexpr uint32_t kSpanFlagWater       = 1u << 1;
inline constexpr uint32_t kSpanFlagFoliage     = 1u << 2;
inline constexpr uint32_t kSpanFlagEmissive    = 1u << 3; // Direct full-block emitter (lava/lamp/glowstone/sea_lantern)

inline constexpr uint8_t  kSpanMetaCoolLight     = 0x80u;   // Bit 7 of meta8: 1=cool cyan light (soul/sea_lantern/beacon/end_rod), 0=warm torch/lava
inline constexpr uint8_t  kSpanMetaNetherCeiling = 0x40u;   // Bit 6 of meta8: 1=Nether roof/ceiling span (instant F9 hide toggle)
inline constexpr uint8_t  kSpanMetaPayloadMask   = 0x3Fu;   // Bits [0..5] of meta8: grass-side hint (1..2) or water depth (0..63)

// 64-bit Vertical Span (8 bytes/span):
//   [0..9]   yTopBiased (10b, worldY + 64, range -64..959)
//   [10..19] spanHeight (10b, 1..1023)
//   [20..23] skyLight4  (4b, 0..15)
//   [24..27] blockLight4(4b, 0..15)
//   [28..31] flags      (4b: Solid, Water, Foliage, Emissive/directEmissive)
//   [32..55] rgb8       (24b: R8 | G8<<8 | B8<<16)
//   [56..63] meta8      (bits 0..6: side-darken / water-depth, bit 7: kSpanMetaCoolLight)
struct ColumnSpan {
    uint64_t packed = 0ull;

    static constexpr ColumnSpan Make(
        int32_t  yTopWorld,
        uint32_t height,
        uint8_t  skyLight,
        uint8_t  blockLight,
        uint8_t  flags,
        uint8_t  r,
        uint8_t  g,
        uint8_t  b,
        uint8_t  meta = 0u
    ) noexcept {
        const uint64_t yBiased = static_cast<uint64_t>((yTopWorld - kWorldMinY) < 0 ? 0 : ((yTopWorld - kWorldMinY) > 1023 ? 1023 : (yTopWorld - kWorldMinY)));
        const uint64_t hClamped = static_cast<uint64_t>(height < 1u ? 1u : (height > 1023u ? 1023u : height));
        const uint64_t lo =
            (yBiased & 0x3FFull) |
            ((hClamped & 0x3FFull) << 10u) |
            ((static_cast<uint64_t>(skyLight) & 0xFull) << 20u) |
            ((static_cast<uint64_t>(blockLight) & 0xFull) << 24u) |
            ((static_cast<uint64_t>(flags) & 0xFull) << 28u);
        const uint64_t hi =
            static_cast<uint64_t>(r) |
            (static_cast<uint64_t>(g) << 8u) |
            (static_cast<uint64_t>(b) << 16u) |
            (static_cast<uint64_t>(meta) << 24u);
        return ColumnSpan{ lo | (hi << 32u) };
    }

    [[nodiscard]] constexpr int32_t  YTopWorld()  const noexcept { return static_cast<int32_t>(packed & 0x3FFull) + kWorldMinY; }
    [[nodiscard]] constexpr int32_t  Height()     const noexcept { return static_cast<int32_t>((packed >> 10u) & 0x3FFull); }
    [[nodiscard]] constexpr int32_t  YBottomWorld() const noexcept { return YTopWorld() - Height() + 1; }
    [[nodiscard]] constexpr uint8_t  SkyLight()   const noexcept { return static_cast<uint8_t>((packed >> 20u) & 0xFull); }
    [[nodiscard]] constexpr uint8_t  BlockLight() const noexcept { return static_cast<uint8_t>((packed >> 24u) & 0xFull); }
    [[nodiscard]] constexpr uint8_t  Flags()      const noexcept { return static_cast<uint8_t>((packed >> 28u) & 0xFull); }
    [[nodiscard]] constexpr uint8_t  R()          const noexcept { return static_cast<uint8_t>((packed >> 32u) & 0xFFull); }
    [[nodiscard]] constexpr uint8_t  G()          const noexcept { return static_cast<uint8_t>((packed >> 40u) & 0xFFull); }
    [[nodiscard]] constexpr uint8_t  B()          const noexcept { return static_cast<uint8_t>((packed >> 48u) & 0xFFull); }
    [[nodiscard]] constexpr uint8_t  Meta()       const noexcept { return static_cast<uint8_t>((packed >> 56u) & 0xFFull); }
};
static_assert(sizeof(ColumnSpan) == 8u, "ColumnSpan must be exactly 8 bytes");

struct SectionKey {
    uint8_t detailLevel = 0u; // 0..6 (column block step = 1 << detailLevel)
    int32_t secX        = 0;  // section coordinate (worldX = secX * (64 << detailLevel))
    int32_t secZ        = 0;

    bool operator==(const SectionKey& o) const noexcept = default;
};

struct SectionKeyHash {
    size_t operator()(const SectionKey& k) const noexcept {
        uint64_t h = static_cast<uint64_t>(k.detailLevel) * 0x9E3779B97F4A7C15ull;
        h ^= static_cast<uint64_t>(static_cast<uint32_t>(k.secX)) * 73856093ull;
        h ^= static_cast<uint64_t>(static_cast<uint32_t>(k.secZ)) * 83492791ull;
        return static_cast<size_t>(h ^ (h >> 32u));
    }
};

struct LodSection {
    SectionKey              key{};
    uint32_t                colOffsets[kSectionColumns + 1u]{}; // prefix offsets into spans[]
    std::vector<ColumnSpan> spans;
    uint16_t                maxHeightMap[kSectionColumns]{};    // biased (worldY + 64) for Tier-2 shadow clipmap

    [[nodiscard]] bool Empty() const noexcept { return spans.empty(); }
    [[nodiscard]] int32_t BlockStep() const noexcept { return 1 << key.detailLevel; }
    [[nodiscard]] int32_t OriginWorldX() const noexcept { return key.secX * (static_cast<int32_t>(kSectionGridDim) << key.detailLevel); }
    [[nodiscard]] int32_t OriginWorldZ() const noexcept { return key.secZ * (static_cast<int32_t>(kSectionGridDim) << key.detailLevel); }
};

// 12-byte vertex-pulled GPU Quad (3 x uint32_t, matches HLSL LodQuad in lod_common.hlsli)
//   word0: x6 (0..63) | z6 (0..63) << 6 | y10 (biased +64) << 12 | w6 (1..64 encoded as w-1) << 22 | face3 << 28 | isWater1 << 31
//   word1: h10 (height/depth 1..1024 encoded as h-1) | rgb24? ->
//     Actually for side faces we need height up to 512 (9b), for top/bottom faces we need lenZ 1..64 (6b):
//     word1: uSpan10 (0..1023: lenZ-1 for top/bot, height-1 for side) | sky4 << 10 | block4 << 14 | flags4 << 18 | meta8 << 22 | pad2
//   word2: r8 | g8 << 8 | b8 << 16 | ao8 << 24
struct alignas(4) LodQuad {
    uint32_t word0 = 0u;
    uint32_t word1 = 0u;
    uint32_t word2 = 0u;
};
static_assert(sizeof(LodQuad) == 12u, "LodQuad must be exactly 12 bytes");

enum FaceDir : uint32_t {
    kFacePosY = 0u,
    kFaceNegY = 1u,
    kFacePosX = 2u,
    kFaceNegX = 3u,
    kFacePosZ = 4u,
    kFaceNegZ = 5u,
};

} // namespace bedrocklod::lod
