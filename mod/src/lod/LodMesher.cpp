#include "lod/LodMesher.h"

#include <algorithm>
#include <cstring>

namespace bedrocklod::lod {
namespace {

inline LodQuad PackQuad(
    uint32_t x,
    uint32_t z,
    int32_t  yWorld,
    uint32_t spanW,   // 1..64
    uint32_t spanH,   // 1..1024 (lenZ for top/bot, height for side)
    uint32_t faceDir, // 0..5
    uint8_t  skyLight,
    uint8_t  blockLight,
    uint8_t  flags,
    uint8_t  meta,
    uint8_t  r,
    uint8_t  g,
    uint8_t  b,
    uint8_t  ao
) noexcept {
    const uint32_t yBiased    = static_cast<uint32_t>(std::clamp(yWorld - kWorldMinY, 0, 1023));
    const uint32_t wEnc       = std::clamp(spanW, 1u, 64u) - 1u;
    const uint32_t hEnc       = std::clamp(spanH, 1u, 1024u) - 1u;
    const uint32_t isWat      = ((flags & kSpanFlagWater) != 0u) ? 1u : 0u;
    const uint32_t directEmit = ((flags & kSpanFlagEmissive) != 0u) ? 1u : 0u;
    const uint32_t coolLight  = ((blockLight > 0u) && ((meta & kSpanMetaCoolLight) != 0u)) ? 1u : 0u;
    const uint32_t netherCeil = ((meta & kSpanMetaNetherCeiling) != 0u) ? 1u : 0u;

    LodQuad q{};
    q.word0 = (x & 63u) |
              ((z & 63u) << 6u) |
              ((yBiased & 1023u) << 12u) |
              ((wEnc & 63u) << 22u) |
              ((faceDir & 7u) << 28u) |
              (isWat << 31u);
    q.word1 = (hEnc & 1023u) |
              ((static_cast<uint32_t>(skyLight) & 15u) << 10u) |
              ((static_cast<uint32_t>(blockLight) & 15u) << 14u) |
              ((static_cast<uint32_t>(flags) & 15u) << 18u) |
              ((static_cast<uint32_t>(meta & kSpanMetaPayloadMask)) << 22u) |
              (directEmit << 29u) |
              (coolLight << 30u) |
              (netherCeil << 31u);
    q.word2 = static_cast<uint32_t>(r) |
              (static_cast<uint32_t>(g) << 8u) |
              (static_cast<uint32_t>(b) << 16u) |
              (static_cast<uint32_t>(ao) << 24u);
    return q;
}

struct SideQuadEntry {
    uint8_t slice; // x for +-X, z for +-Z (0..63)
    uint8_t along; // z for +-X, x for +-Z (0..63)
    int16_t yBot;
    int16_t yTop;
    uint8_t r;
    uint8_t g;
    uint8_t b;
    uint8_t sky;
    uint8_t blk;
    uint8_t flags;
    uint8_t meta;
    uint8_t ao;

    bool SameRunStyle(const SideQuadEntry& o) const noexcept {
        return slice == o.slice &&
               yTop == o.yTop &&
               yBot == o.yBot &&
               r == o.r && g == o.g && b == o.b &&
               sky == o.sky && blk == o.blk &&
               flags == o.flags &&
               ao == o.ao &&
               ((meta & (kSpanMetaCoolLight | kSpanMetaNetherCeiling | kSpanMetaPayloadMask)) ==
                (o.meta & (kSpanMetaCoolLight | kSpanMetaNetherCeiling | kSpanMetaPayloadMask)));
    }
};

struct YInterval {
    int32_t bot;
    int32_t top;
};

// Pure interval subtraction: starts with [yBot, yTop] and removes every occluding neighbor span interval.
// Water never occludes solid faces; solid and water both occlude water faces.
uint32_t SubtractNeighborIntervals(
    const LodSection& sec,
    int nx,
    int nz,
    int32_t yBot,
    int32_t yTop,
    bool isWater,
    YInterval outRem[8]
) noexcept {
    const uint32_t col = static_cast<uint32_t>(nz) * kSectionGridDim + static_cast<uint32_t>(nx);
    const uint32_t beg = sec.colOffsets[col];
    const uint32_t end = sec.colOffsets[col + 1u];

    // Inside partially captured Realms DL0 sections, an empty neighbor column is an uncaptured chunk,
    // NOT a 130-block abyss: NEVER emit vertical water walls into void, and cap grounded solid skirts cleanly!
    int32_t effBot = yBot;
    if (beg >= end) {
        if (isWater) {
            return 0u;
        } else if (yBot <= kWorldMinY + 8) {
            effBot = std::max(yBot, yTop - 4);
        }
    }

    uint32_t count = 1u;
    outRem[0] = YInterval{ effBot, yTop };

    for (uint32_t i = beg; i < end && count > 0u; ++i) {
        const ColumnSpan ns = sec.spans[i];
        const bool nWater = (ns.Flags() & kSpanFlagWater) != 0u;
        if (!isWater && nWater) continue; // Water never occludes solid sides

        const int32_t nBot = ns.YBottomWorld();
        const int32_t nTop = ns.YTopWorld();
        YInterval next[8]{};
        uint32_t nextCnt = 0u;
        for (uint32_t k = 0u; k < count; ++k) {
            const int32_t a = outRem[k].bot;
            const int32_t b = outRem[k].top;
            if (nTop < a || nBot > b) {
                if (nextCnt < 8u) next[nextCnt++] = YInterval{ a, b };
            } else {
                if (a < nBot && nextCnt < 8u) {
                    next[nextCnt++] = YInterval{ a, nBot - 1 };
                }
                if (b > nTop && nextCnt < 8u) {
                    next[nextCnt++] = YInterval{ nTop + 1, b };
                }
            }
        }
        count = nextCnt;
        for (uint32_t k = 0u; k < count; ++k) outRem[k] = next[k];
    }
    return count;
}

void GreedyMergeSideBucket(
    std::vector<SideQuadEntry>& entries,
    uint32_t faceDir,
    bool isXFace,
    bool splitQuadrants,
    std::vector<LodQuad>& dst
) {
    if (entries.empty()) return;
    std::sort(entries.begin(), entries.end(), [](const SideQuadEntry& a, const SideQuadEntry& b) {
        if (a.slice != b.slice) return a.slice < b.slice;
        if (a.yTop != b.yTop) return a.yTop > b.yTop;
        if (a.yBot != b.yBot) return a.yBot < b.yBot;
        return a.along < b.along;
    });

    const size_t n = entries.size();
    size_t i = 0u;
    while (i < n) {
        const SideQuadEntry& base = entries[i];
        uint32_t spanW = 1u;
        size_t j = i + 1u;
        while (j < n) {
            const SideQuadEntry& nxt = entries[j];
            const uint32_t expectedAlong = static_cast<uint32_t>(base.along) + spanW;
            if (splitQuadrants && expectedAlong == 32u) break; // Strict 4-bit quadrant boundary on DL1..DL5
            if (!base.SameRunStyle(nxt) || static_cast<uint32_t>(nxt.along) != expectedAlong) break;
            ++spanW;
            ++j;
        }
        const uint32_t qx = isXFace ? static_cast<uint32_t>(base.slice) : static_cast<uint32_t>(base.along);
        const uint32_t qz = isXFace ? static_cast<uint32_t>(base.along) : static_cast<uint32_t>(base.slice);
        const uint32_t h  = static_cast<uint32_t>(std::max<int32_t>(1, static_cast<int32_t>(base.yTop) - static_cast<int32_t>(base.yBot) + 1));
        dst.push_back(PackQuad(
            qx, qz, static_cast<int32_t>(base.yTop) + 1, spanW, h, faceDir,
            base.sky, base.blk, base.flags, base.meta,
            base.r, base.g, base.b, base.ao
        ));
        i = j;
    }
}

struct TopCell {
    bool    valid = false;
    int32_t y     = 0;
    uint8_t r = 0, g = 0, b = 0, sky = 0, blk = 0, flags = 0, meta = 0, ao = 255;

    bool SameMergeKey(const TopCell& o) const noexcept {
        if (!valid || !o.valid || y != o.y || flags != o.flags || sky != o.sky || blk != o.blk ||
            r != o.r || g != o.g || b != o.b || ao != o.ao) {
            return false;
        }
        if ((meta & (kSpanMetaCoolLight | kSpanMetaNetherCeiling)) !=
            (o.meta & (kSpanMetaCoolLight | kSpanMetaNetherCeiling))) {
            return false;
        }
        if ((flags & kSpanFlagWater) != 0u) {
            // Quantize water depth into 1-block buckets 0..4 and merge deep water >= 5 blocks together
            // so shallow shoreline depth never smears into rectangular strips across deep bays!
            const uint32_t dA = std::min<uint32_t>((meta & kSpanMetaPayloadMask) >> 2u, 5u);
            const uint32_t dB = std::min<uint32_t>((o.meta & kSpanMetaPayloadMask) >> 2u, 5u);
            return dA == dB;
        }
        return (meta & kSpanMetaPayloadMask) == (o.meta & kSpanMetaPayloadMask);
    }
};

} // namespace

void LodMesher::BuildSectionMesh(const LodSection& sec,
                                 SectionMeshResult& out,
                                 bool enableProceduralFlora,
                                 bool lowVramTier) {
    out.key = sec.key;
    out.opaqueQuads.clear();
    out.waterQuads.clear();
    std::memcpy(out.maxHeightMap, sec.maxHeightMap, sizeof(out.maxHeightMap));
    std::memset(out.topColorMap, 0, sizeof(out.topColorMap));
    if (sec.Empty()) return;

    out.opaqueQuads.reserve(sec.spans.size() * 2u);
    out.waterQuads.reserve(sec.spans.size() / 4u + 64u);

    // 1. Greedy 2D meshing for topmost surface layer + pure interval-subtraction vertical side buckets
    TopCell topGrid[kSectionColumns]{};
    TopCell watGrid[kSectionColumns]{};
    std::vector<SideQuadEntry> sideOpaque[4];
    std::vector<SideQuadEntry> sideWater[4];
    for (int d = 0; d < 4; ++d) {
        sideOpaque[d].reserve(sec.spans.size() / 2u + 64u);
        sideWater[d].reserve(64u);
    }

    const uint8_t detailLevel = sec.key.detailLevel;

    for (uint32_t z = 0u; z < kSectionGridDim; ++z) {
        for (uint32_t x = 0u; x < kSectionGridDim; ++x) {
            const uint32_t col = z * kSectionGridDim + x;
            const uint32_t beg = sec.colOffsets[col];
            const uint32_t end = sec.colOffsets[col + 1u];
            if (beg >= end) continue;

            // Compute subtle 4-neighbor macro-AO on topmost solid/water surface
            const uint16_t hCenter = sec.maxHeightMap[col];
            uint32_t higherNeighbors = 0u;
            if (x > 0u  && sec.maxHeightMap[col - 1u] > hCenter + 1u) ++higherNeighbors;
            if (x < 63u && sec.maxHeightMap[col + 1u] > hCenter + 1u) ++higherNeighbors;
            if (z > 0u  && sec.maxHeightMap[col - 64u] > hCenter + 1u) ++higherNeighbors;
            if (z < 63u && sec.maxHeightMap[col + 64u] > hCenter + 1u) ++higherNeighbors;
            const uint8_t macroAo = static_cast<uint8_t>(255u - higherNeighbors * 24u);

            bool placedTopSolid = false;
            bool placedTopWater = false;

            // LOD water is 100% opaque (analytical Beer-Lambert depth absorption from packed waterDepth):
            // find topmost sea/lake water surface in this column so buried seabed spans strictly below it
            // are NEVER meshed (eliminates submerged seabed/skirt leaks AND cuts ocean quad count ~25%!).
            bool    hasOpaqueWaterCover = false;
            int32_t opaqueWaterTopY     = kWorldMinY;
            for (uint32_t si = beg; si < end; ++si) {
                const ColumnSpan sp = sec.spans[si];
                if ((sp.Flags() & kSpanFlagWater) != 0u && sp.YTopWorld() <= 64) {
                    if (!hasOpaqueWaterCover || sp.YTopWorld() > opaqueWaterTopY) {
                        hasOpaqueWaterCover = true;
                        opaqueWaterTopY     = sp.YTopWorld();
                    }
                }
            }

            for (uint32_t si = beg; si < end; ++si) {
                const ColumnSpan sp = sec.spans[si];
                const bool isWater  = (sp.Flags() & kSpanFlagWater) != 0u;
                const int32_t yTop  = sp.YTopWorld();
                const int32_t yBot  = sp.YBottomWorld();
                if (!isWater && hasOpaqueWaterCover && yTop < opaqueWaterTopY) {
                    continue;
                }
                const int32_t spH   = yTop - yBot + 1;
                // Sanitize legacy/merged coarse emissive flags: never let thick grounded stone mountains
                // or low-blocklight DL1..DL5 spans turn into giant glowing billboards when fallback tiles draw!
                uint8_t safeFlags = sp.Flags();
                if ((safeFlags & kSpanFlagEmissive) != 0u && detailLevel >= 1u) {
                    const bool isFieryLava = (sp.R() >= 175u && sp.R() > static_cast<uint32_t>(sp.B()) * 2u);
                    const bool isThickGround = (yBot <= kWorldMinY + 8) || (spH > 10);
                    const bool isCoarseWeak  = (detailLevel >= 2u) && (sp.BlockLight() < 12u);
                    if (!isFieryLava && (isThickGround || isCoarseWeak)) {
                        safeFlags = static_cast<uint8_t>(safeFlags & ~kSpanFlagEmissive);
                    }
                }
                const uint8_t sideFlags = ((safeFlags & kSpanFlagEmissive) != 0u && detailLevel >= 1u &&
                                           spH > 8 && !(sp.R() >= 175u && sp.R() > static_cast<uint32_t>(sp.B()) * 2u))
                    ? static_cast<uint8_t>(safeFlags & ~kSpanFlagEmissive)
                    : safeFlags;

                // On coarse distant rings (DL3..DL5), skip buried subsurface solid spans beneath topmost solid surface.
                // On DL0..DL2, ALWAYS preserve all non-buried solid & water spans so ground & lakes beneath
                // airships, bridges, and giant trees remain 100% intact!
                if (!isWater && placedTopSolid && detailLevel >= 3u) {
                    continue;
                }

                if (isWater && !placedTopWater) {
                    placedTopWater = true;
                    watGrid[col] = TopCell{ true, yTop, sp.R(), sp.G(), sp.B(), sp.SkyLight(), sp.BlockLight(), safeFlags, sp.Meta(), 255u };
                    if (out.topColorMap[col] == 0u) {
                        out.topColorMap[col] = static_cast<uint32_t>(sp.R()) |
                                               (static_cast<uint32_t>(sp.G()) << 8u) |
                                               (static_cast<uint32_t>(sp.B()) << 16u) |
                                               (0xFFu << 24u); // 0xFF alpha = water surface hint
                    }
                } else if (!isWater && !placedTopSolid) {
                    placedTopSolid = true;
                    topGrid[col] = TopCell{ true, yTop, sp.R(), sp.G(), sp.B(), sp.SkyLight(), sp.BlockLight(), safeFlags, sp.Meta(), macroAo };
                    if (out.topColorMap[col] == 0u && (sp.Meta() & kSpanMetaNetherCeiling) == 0u) {
                        const uint32_t aHint = ((safeFlags & kSpanFlagEmissive) != 0u) ? 0xC0u
                                             : (((safeFlags & kSpanFlagFoliage) != 0u) ? 0x80u : 0x40u);
                        out.topColorMap[col] = static_cast<uint32_t>(sp.R()) |
                                               (static_cast<uint32_t>(sp.G()) << 8u) |
                                               (static_cast<uint32_t>(sp.B()) << 16u) |
                                               (aHint << 24u);
                    }
                } else {
                    // Secondary ground/water/deck beneath an overhang, airship, bridge, or giant tree canopy
                    auto& dst = isWater ? out.waterQuads : out.opaqueQuads;
                    dst.push_back(PackQuad(x, z, yTop + 1, 1u, 1u, kFacePosY,
                                           sp.SkyLight(), sp.BlockLight(), safeFlags, sp.Meta(),
                                           sp.R(), sp.G(), sp.B(), macroAo));
                }

                // Exact underside (-Y) emission on DL0..DL2:
                // Emit IF AND ONLY IF !isWater && yBot > kWorldMinY + 8 AND no solid span sits at yBot - 1 in this column.
                if (detailLevel <= 2u && !isWater && yBot > kWorldMinY + 8) {
                    bool solidDirectlyBelow = false;
                    for (uint32_t sj = beg; sj < end; ++sj) {
                        if (sj == si) continue;
                        const ColumnSpan ns = sec.spans[sj];
                        if ((ns.Flags() & kSpanFlagWater) != 0u) continue;
                        if (ns.YTopWorld() >= yBot - 1 && ns.YBottomWorld() <= yBot - 1) {
                            solidDirectlyBelow = true;
                            break;
                        }
                    }
                    if (!solidDirectlyBelow) {
                        // Open-air floating undersides (yBot > 64: airship hulls, bridges) receive strong
                        // sky/ground bounce from below in VibrantPT — avoid dark charcoal undersides!
                        const bool isFloatingSky = (yBot > 64);
                        const uint8_t underSky = isFloatingSky
                            ? std::max<uint8_t>(sp.SkyLight(), 11u)
                            : static_cast<uint8_t>(sp.SkyLight() / 2u);
                        const uint8_t underAo  = isFloatingSky ? 224u : 185u;
                        out.opaqueQuads.push_back(PackQuad(
                            x, z, yBot, 1u, 1u, kFaceNegY,
                            underSky, sp.BlockLight(), safeFlags, sp.Meta(),
                            sp.R(), sp.G(), sp.B(), underAo
                        ));
                    }
                }

                // Pure Interval-Subtraction Vertical Side Culling (+X, -X, +Z, -Z) -> fed into 2D greedy merger!
                uint8_t sideR = sp.R(), sideG = sp.G(), sideB = sp.B();
                if ((sp.Meta() & kSpanMetaPayloadMask) == 1u && !isWater) {
                    // Grass-block side blends gently toward earthy dirt-brown
                    sideR = static_cast<uint8_t>((int(sideR) + 134 * 2) / 3);
                    sideG = static_cast<uint8_t>((int(sideG) + 96 * 2) / 3);
                    sideB = static_cast<uint8_t>((int(sideB) + 67 * 2) / 3);
                }

                const bool isGroundedFoundation = (!isWater && yBot <= kWorldMinY + 8);
                static constexpr int kDx[4] = { 1, -1, 0, 0 };
                static constexpr int kDz[4] = { 0, 0, 1, -1 };

                for (int d = 0; d < 4; ++d) {
                    const int nx = static_cast<int>(x) + kDx[d];
                    const int nz = static_cast<int>(z) + kDz[d];
                    const bool isXFace = (d == 0 || d == 1);
                    const uint8_t slice = static_cast<uint8_t>(isXFace ? x : z);
                    const uint8_t along = static_cast<uint8_t>(isXFace ? z : x);
                    auto& bucket = isWater ? sideWater[d] : sideOpaque[d];

                    if (nx < 0 || nx >= static_cast<int>(kSectionGridDim) ||
                        nz < 0 || nz >= static_cast<int>(kSectionGridDim)) {
                        // Never emit vertical water walls along flat sea-level section borders (eliminates ocean strip artifacts!)
                        if (isWater && yTop <= 63) continue;
                        // Section border: extend bounded seam-sealing skirt for grounded foundations only (never -64 abyss walls
                        // on partial Realms borders, and never extrude floating airships/bridges/canopies downward!).
                        const int32_t borderBot = isWater
                            ? std::max(yBot, yTop - 1)
                            : (isGroundedFoundation ? std::max(kWorldMinY, yTop - 16) : yBot);
                        bucket.push_back(SideQuadEntry{
                            slice, along,
                            static_cast<int16_t>(borderBot), static_cast<int16_t>(yTop),
                            sideR, sideG, sideB,
                            sp.SkyLight(), sp.BlockLight(), sideFlags, sp.Meta(), 235u
                        });
                    } else {
                        YInterval rem[8]{};
                        const uint32_t remCnt = SubtractNeighborIntervals(sec, nx, nz, yBot, yTop, isWater, rem);
                        for (uint32_t k = 0u; k < remCnt; ++k) {
                            if (rem[k].bot > rem[k].top) continue;
                            bucket.push_back(SideQuadEntry{
                                slice, along,
                                static_cast<int16_t>(rem[k].bot), static_cast<int16_t>(rem[k].top),
                                sideR, sideG, sideB,
                                sp.SkyLight(), sp.BlockLight(), sideFlags, sp.Meta(), 235u
                            });
                        }
                    }
                }
            }
        }
    }

    // 2. Run 2D horizontal greedy merger on vertical side faces (+X, -X, +Z, -Z)
    //    On DL1..DL5, split cleanly at x=32 / z=32 midpoint seams so 4-bit quadrant parent culling is 100% crisp!
    const bool splitQuadrants = (detailLevel >= 1u);
    static constexpr uint32_t kSideFaceDirs[4] = { kFacePosX, kFaceNegX, kFacePosZ, kFaceNegZ };
    for (int d = 0; d < 4; ++d) {
        const bool isXFace = (d == 0 || d == 1);
        GreedyMergeSideBucket(sideOpaque[d], kSideFaceDirs[d], isXFace, splitQuadrants, out.opaqueQuads);
        GreedyMergeSideBucket(sideWater[d],  kSideFaceDirs[d], isXFace, splitQuadrants, out.waterQuads);
    }

    // 3. Run greedy 2D rectangle merger on topGrid & watGrid
    auto greedyMergeTop = [splitQuadrants](TopCell grid[kSectionColumns], std::vector<LodQuad>& dst) {
        uint8_t visited[kSectionColumns]{};
        for (uint32_t z = 0u; z < kSectionGridDim; ++z) {
            const uint32_t zLimit = (splitQuadrants && z < 32u) ? 32u : kSectionGridDim;
            for (uint32_t x = 0u; x < kSectionGridDim; ++x) {
                const uint32_t idx = z * kSectionGridDim + x;
                if (visited[idx] || !grid[idx].valid) continue;
                const TopCell& base = grid[idx];
                const uint32_t xLimit = (splitQuadrants && x < 32u) ? 32u : kSectionGridDim;

                uint32_t w = 1u;
                while (x + w < xLimit && !visited[idx + w] && base.SameMergeKey(grid[idx + w])) {
                    ++w;
                }
                uint32_t d = 1u;
                while (z + d < zLimit) {
                    bool rowOk = true;
                    for (uint32_t k = 0u; k < w; ++k) {
                        const uint32_t rIdx = (z + d) * kSectionGridDim + (x + k);
                        if (visited[rIdx] || !base.SameMergeKey(grid[rIdx])) { rowOk = false; break; }
                    }
                    if (!rowOk) break;
                    ++d;
                }
                for (uint32_t dz = 0u; dz < d; ++dz) {
                    for (uint32_t dx = 0u; dx < w; ++dx) {
                        visited[(z + dz) * kSectionGridDim + (x + dx)] = 1u;
                    }
                }
                dst.push_back(PackQuad(
                    x, z, base.y + 1, w, d, kFacePosY,
                    base.sky, base.blk, base.flags, base.meta,
                    base.r, base.g, base.b, base.ao
                ));
            }
        }
    };

    greedyMergeTop(topGrid, out.opaqueQuads);
    greedyMergeTop(watGrid, out.waterQuads);

    // 4. Budgeted 3D Crossed-Quad Flora Tufts on DL0 (512 quads Desktop / 320 quads LowVram4GB per 64x64 section)
    if (enableProceduralFlora && detailLevel == 0u) {
        const int32_t originX = sec.key.secX * static_cast<int32_t>(kSectionGridDim);
        const int32_t originZ = sec.key.secZ * static_cast<int32_t>(kSectionGridDim);
        uint32_t floraQuadsEmitted = 0u;
        const uint32_t maxFloraQuadsPerSection = lowVramTier ? 320u : 512u;

        for (uint32_t z = 0u; z < kSectionGridDim && floraQuadsEmitted + 2u <= maxFloraQuadsPerSection; ++z) {
            for (uint32_t x = 0u; x < kSectionGridDim && floraQuadsEmitted + 2u <= maxFloraQuadsPerSection; ++x) {
                const uint32_t idx = z * kSectionGridDim + x;
                const TopCell& tc = topGrid[idx];
                if (!tc.valid || watGrid[idx].valid) continue;
                if ((tc.flags & (kSpanFlagWater | kSpanFlagFoliage | kSpanFlagEmissive)) != 0u) continue;
                if (tc.sky < 12u || (tc.meta & kSpanMetaNetherCeiling) != 0u) continue;

                // Eligible dry grass / meadow / cherry / savanna top surfaces
                const uint8_t mPayload = static_cast<uint8_t>(tc.meta & kSpanMetaPayloadMask);
                const bool isGrassCell = (mPayload == 1u || mPayload == 2u) ||
                                         (tc.g > tc.b + 16u && tc.g >= 80u && tc.r < 190u);
                if (!isGrassCell) continue;

                const int32_t wx = originX + static_cast<int32_t>(x);
                const int32_t wz = originZ + static_cast<int32_t>(z);
                uint32_t h = (static_cast<uint32_t>(wx) * 374761393u) ^ (static_cast<uint32_t>(wz) * 668265263u) ^ 0x9E3779B9u;
                h = (h ^ (h >> 13u)) * 1274126177u;
                h ^= (h >> 16u);
                if ((h & 0xFFFFu) >= 7200u) continue; // ~11.0% of eligible grass cells

                // Lift cell's pack-resolved grass tint for blades, or accent with sparse biome wildflowers (~28%)
                uint8_t fr = static_cast<uint8_t>(std::min<uint32_t>(248u, (static_cast<uint32_t>(tc.r) * 112u) / 100u + 4u));
                uint8_t fg = static_cast<uint8_t>(std::min<uint32_t>(248u, (static_cast<uint32_t>(tc.g) * 114u) / 100u + 6u));
                uint8_t fb = static_cast<uint8_t>(std::min<uint32_t>(248u, (static_cast<uint32_t>(tc.b) * 108u) / 100u + 3u));
                const uint32_t fKind = (h >> 16u) & 31u;
                if (fKind < 9u) {
                    if (tc.r > tc.g + 12u) {
                        fr = 198u; fg = 176u; fb = 82u;  // Savanna dry golden grass tuft
                    } else if (tc.r > 180u && tc.b > 140u) {
                        fr = 244u; fg = 167u; fb = 193u; // Cherry petal tuft
                    } else if (fKind < 4u) {
                        fr = 242u; fg = 216u; fb = 60u;  // Dandelion gold
                    } else if (fKind < 7u) {
                        fr = 224u; fg = 58u;  fb = 48u;  // Poppy red
                    } else {
                        fr = 112u; fg = 174u; fb = 244u; // Cornflower blue
                    }
                }

                // Emit double-sided vertical blade pair (alternating X-plane vs Z-plane for full 360 deg visibility)
                const bool useXPlane = ((h >> 24u) & 1u) != 0u;
                const uint32_t fA = useXPlane ? kFacePosX : kFacePosZ;
                const uint32_t fB = useXPlane ? kFaceNegX : kFaceNegZ;
                const uint8_t flFlags = static_cast<uint8_t>(kSpanFlagSolid | kSpanFlagFoliage);
                out.opaqueQuads.push_back(PackQuad(x, z, tc.y + 2, 1u, 1u, fA, tc.sky, tc.blk, flFlags, 0u, fr, fg, fb, 245u));
                out.opaqueQuads.push_back(PackQuad(x, z, tc.y + 2, 1u, 1u, fB, tc.sky, tc.blk, flFlags, 0u, fr, fg, fb, 245u));
                floraQuadsEmitted += 2u;
            }
        }
    }
}

} // namespace bedrocklod::lod
