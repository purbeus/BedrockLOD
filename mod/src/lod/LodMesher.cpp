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

// Checks whether a neighbor column occludes the vertical interval [yBot, yTop] for a solid/water span
bool ColumnOccludes(const LodSection& sec, int nx, int nz, int32_t yTop, int32_t yBot, bool isWater) noexcept {
    if (nx < 0 || nx >= static_cast<int>(kSectionGridDim) || nz < 0 || nz >= static_cast<int>(kSectionGridDim)) {
        return false; // Always emit section skirt faces on borders to avoid cracks across LOD rings
    }
    const uint32_t col = static_cast<uint32_t>(nz) * kSectionGridDim + static_cast<uint32_t>(nx);
    const uint32_t beg = sec.colOffsets[col];
    const uint32_t end = sec.colOffsets[col + 1u];
    for (uint32_t i = beg; i < end; ++i) {
        const ColumnSpan ns = sec.spans[i];
        const bool nWater = (ns.Flags() & kSpanFlagWater) != 0u;
        if (!isWater && nWater) continue; // Water does not occlude solid sides
        if (ns.YTopWorld() >= yTop && ns.YBottomWorld() <= yBot) return true;
    }
    return false;
}

// Returns the topmost solid Y in neighbor column (nx, nz), or kWorldMinY if out-of-bounds or empty.
int32_t NeighborTopSolidY(const LodSection& sec, int nx, int nz, bool& outHasNeighbor) noexcept {
    outHasNeighbor = false;
    if (nx < 0 || nx >= static_cast<int>(kSectionGridDim) || nz < 0 || nz >= static_cast<int>(kSectionGridDim)) {
        return kWorldMinY;
    }
    const uint32_t col = static_cast<uint32_t>(nz) * kSectionGridDim + static_cast<uint32_t>(nx);
    const uint32_t beg = sec.colOffsets[col];
    const uint32_t end = sec.colOffsets[col + 1u];
    for (uint32_t i = beg; i < end; ++i) {
        const ColumnSpan ns = sec.spans[i];
        if ((ns.Flags() & kSpanFlagWater) == 0u) {
            outHasNeighbor = true;
            return ns.YTopWorld();
        }
    }
    return kWorldMinY;
}

struct TopCell {
    bool    valid = false;
    int32_t y     = 0;
    uint8_t r = 0, g = 0, b = 0, sky = 0, blk = 0, flags = 0, meta = 0, ao = 255;

    bool SameMergeKey(const TopCell& o) const noexcept {
        return valid && o.valid &&
               y == o.y && flags == o.flags && sky == o.sky && blk == o.blk &&
               ((meta & (kSpanMetaCoolLight | kSpanMetaNetherCeiling)) == (o.meta & (kSpanMetaCoolLight | kSpanMetaNetherCeiling))) &&
               r == o.r && g == o.g && b == o.b && ao == o.ao;
    }
};

} // namespace

void LodMesher::BuildSectionMesh(const LodSection& sec, SectionMeshResult& out, bool enableProceduralFlora) {
    out.key = sec.key;
    out.opaqueQuads.clear();
    out.waterQuads.clear();
    std::memcpy(out.maxHeightMap, sec.maxHeightMap, sizeof(out.maxHeightMap));
    std::memset(out.topColorMap, 0, sizeof(out.topColorMap));
    if (sec.Empty()) return;

    out.opaqueQuads.reserve(sec.spans.size() * 2u);
    out.waterQuads.reserve(sec.spans.size() / 4u + 64u);

    // 1. Greedy 2D meshing for topmost surface layer (massive quad reduction on plains, oceans, roofs)
    TopCell topGrid[kSectionColumns]{};
    TopCell watGrid[kSectionColumns]{};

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

            const uint8_t detailLevel = sec.key.detailLevel;
            bool placedTopSolid = false;
            bool placedTopWater = false;

            // Precompute maximum in-bounds cardinal neighbor top solid Y so we ONLY classify a span as
            // isolated midair if ALL in-bounds neighbors sit strictly below (yBot - 5) at high altitude (yBot >= 74).
            // Normal steep hills, riverbanks, and coastlines ALWAYS have at least one sloped neighbor -> full skirts!
            int32_t maxNbrTopY       = kWorldMinY;
            uint32_t inBoundsNbrCount = 0u;
            {
                static constexpr int kDxN[4] = { 1, -1, 0, 0 };
                static constexpr int kDzN[4] = { 0, 0, 1, -1 };
                for (int d = 0; d < 4; ++d) {
                    const int nx = static_cast<int>(x) + kDxN[d];
                    const int nz = static_cast<int>(z) + kDzN[d];
                    if (nx < 0 || nx >= static_cast<int>(kSectionGridDim) || nz < 0 || nz >= static_cast<int>(kSectionGridDim)) {
                        continue;
                    }
                    ++inBoundsNbrCount;
                    bool hn = false;
                    const int32_t nt = NeighborTopSolidY(sec, nx, nz, hn);
                    if (hn) {
                        maxNbrTopY = std::max(maxNbrTopY, nt);
                    }
                }
            }

            int32_t prevSolidBot = 9999;
            for (uint32_t si = beg; si < end; ++si) {
                const ColumnSpan sp = sec.spans[si];
                const bool isWater  = (sp.Flags() & kSpanFlagWater) != 0u;
                const int32_t yTop  = sp.YTopWorld();
                const int32_t yBot  = sp.YBottomWorld();
                const uint32_t h    = static_cast<uint32_t>(std::max(1, sp.Height()));

                // On coarse distant rings (DL3..DL5), skip buried subsurface solid spans beneath an already-emitted
                // topmost solid surface. On DL0..DL2, ALWAYS preserve secondary solid/water spans beneath a real air gap
                // (>= 2 blocks) so terrain & ocean underneath airships, bridges, and giant trees never vanish!
                if (!isWater && placedTopSolid) {
                    const bool hasAirGapAbove = (prevSolidBot - yTop >= 2);
                    if (detailLevel >= 3u || (detailLevel == 2u && !hasAirGapAbove)) {
                        continue;
                    }
                }

                // Strict Hanging/Floating Span Heuristic (eliminates X-ray hillsides & coastlines!):
                //   Case A (True Multi-Span Overhang): another solid or water span sits strictly below in this column (gap >= 2)
                //   Case B (True Sky Island / High Airship): yBot >= 74 AND ALL in-bounds cardinal neighbors < yBot - 5
                bool hasSpanBelowWithGap = false;
                if (!isWater) {
                    for (uint32_t sj = si + 1u; sj < end; ++sj) {
                        if (sec.spans[sj].YTopWorld() <= yBot - 2) {
                            hasSpanBelowWithGap = true;
                            break;
                        }
                    }
                }
                const bool isIsolatedSkySpan = !isWater && (yBot >= 74) && (inBoundsNbrCount > 0u) && (maxNbrTopY < yBot - 5);
                const bool isHangingSpan     = hasSpanBelowWithGap || isIsolatedSkySpan;
                const bool needsSolidSkirt   = !isWater && !isHangingSpan;

                if (isWater && !placedTopWater) {
                    placedTopWater = true;
                    watGrid[col] = TopCell{ true, yTop, sp.R(), sp.G(), sp.B(), sp.SkyLight(), sp.BlockLight(), sp.Flags(), sp.Meta(), 255u };
                    if (out.topColorMap[col] == 0u) {
                        out.topColorMap[col] = static_cast<uint32_t>(sp.R()) |
                                               (static_cast<uint32_t>(sp.G()) << 8u) |
                                               (static_cast<uint32_t>(sp.B()) << 16u) |
                                               (0xFFu << 24u); // 0xFF alpha = water surface hint
                    }
                } else if (!isWater && !placedTopSolid) {
                    placedTopSolid = true;
                    topGrid[col] = TopCell{ true, yTop, sp.R(), sp.G(), sp.B(), sp.SkyLight(), sp.BlockLight(), sp.Flags(), sp.Meta(), macroAo };
                    if (out.topColorMap[col] == 0u && (sp.Meta() & kSpanMetaNetherCeiling) == 0u) {
                        const uint32_t aHint = ((sp.Flags() & kSpanFlagEmissive) != 0u) ? 0xC0u
                                             : (((sp.Flags() & kSpanFlagFoliage) != 0u) ? 0x80u : 0x40u);
                        out.topColorMap[col] = static_cast<uint32_t>(sp.R()) |
                                               (static_cast<uint32_t>(sp.G()) << 8u) |
                                               (static_cast<uint32_t>(sp.B()) << 16u) |
                                               (aHint << 24u);
                    }
                } else {
                    // Secondary overhang / ground beneath airship / cavern ceiling / seafloor top face
                    auto& dst = isWater ? out.waterQuads : out.opaqueQuads;
                    dst.push_back(PackQuad(x, z, yTop + 1, 1u, 1u, kFacePosY,
                                           sp.SkyLight(), sp.BlockLight(), sp.Flags(), sp.Meta(),
                                           sp.R(), sp.G(), sp.B(), macroAo));
                }

                // Emit crisp underside (-Y) face on DL0..DL2 ONLY for genuine overhangs or isolated sky structures
                if (detailLevel <= 2u && isHangingSpan) {
                    out.opaqueQuads.push_back(PackQuad(
                        x, z, yBot, 1u, 1u, kFaceNegY,
                        static_cast<uint8_t>(sp.SkyLight() / 2u), sp.BlockLight(), sp.Flags(), sp.Meta(),
                        sp.R(), sp.G(), sp.B(), 180u
                    ));
                }
                if (!isWater) {
                    prevSolidBot = yBot;
                }

                // Side faces (+X, -X, +Z, -Z) with strict exposed-interval neighbor-column culling
                uint8_t sideR = sp.R(), sideG = sp.G(), sideB = sp.B();
                if ((sp.Meta() & kSpanMetaPayloadMask) == 1u && !isWater) {
                    // Grass-block side blends gently toward earthy dirt-brown
                    sideR = static_cast<uint8_t>((int(sideR) + 134 * 2) / 3);
                    sideG = static_cast<uint8_t>((int(sideG) + 96 * 2) / 3);
                    sideB = static_cast<uint8_t>((int(sideB) + 67 * 2) / 3);
                }
                auto& sideDst = isWater ? out.waterQuads : out.opaqueQuads;
                static constexpr int kDx[4] = { 1, -1, 0, 0 };
                static constexpr int kDz[4] = { 0, 0, 1, -1 };
                static constexpr uint32_t kFace[4] = { kFacePosX, kFaceNegX, kFacePosZ, kFaceNegZ };

                for (int d = 0; d < 4; ++d) {
                    const int nx = static_cast<int>(x) + kDx[d];
                    const int nz = static_cast<int>(z) + kDz[d];
                    if (!ColumnOccludes(sec, nx, nz, yTop, yBot, isWater)) {
                        int32_t emitBot = yBot;
                        int32_t emitTop = yTop;
                        if (needsSolidSkirt) {
                            bool hasNbr = false;
                            const int32_t nTop = NeighborTopSolidY(sec, nx, nz, hasNbr);
                            if (hasNbr) {
                                // Seal ALL normal grounded terrain cliff & shoreline steps down to neighbor floor (zero X-ray hillsides!)
                                if (nTop < yTop) {
                                    emitBot = std::min(emitBot, nTop);
                                }
                            } else {
                                // Section border or empty neighbor: extend grounded terrain skirts cleanly to seal ring seams
                                const int32_t skirtFloor = (detailLevel >= 2u)
                                    ? kWorldMinY
                                    : std::max(kWorldMinY, std::min(yBot, yTop - 32));
                                emitBot = std::min(emitBot, skirtFloor);
                            }
                        }

                        if (nx >= 0 && nx < 64 && nz >= 0 && nz < 64) {
                            const uint32_t nCol = static_cast<uint32_t>(nz * 64 + nx);
                            const uint32_t nb = sec.colOffsets[nCol];
                            const uint32_t ne = sec.colOffsets[nCol + 1u];
                            for (int pass = 0; pass < 2; ++pass) {
                                for (uint32_t ni = nb; ni < ne; ++ni) {
                                    const ColumnSpan ns = sec.spans[ni];
                                    if (!isWater && (ns.Flags() & kSpanFlagWater) != 0u) continue;
                                    const int32_t nt = ns.YTopWorld();
                                    const int32_t nbw = ns.YBottomWorld();
                                    if (nt >= emitBot && nbw <= emitBot) {
                                        emitBot = nt + 1;
                                    }
                                    if (nbw <= emitTop && nt >= emitTop) {
                                        emitTop = nbw - 1;
                                    }
                                }
                            }
                        }
                        if (emitBot > emitTop) continue;
                        const uint32_t emitH = static_cast<uint32_t>(emitTop - emitBot + 1);
                        const uint32_t maxAllowedH = needsSolidSkirt ? 1024u : h;
                        sideDst.push_back(PackQuad(
                            x, z, emitTop + 1, 1u, std::min(emitH, maxAllowedH), kFace[d],
                            sp.SkyLight(), sp.BlockLight(), sp.Flags(), sp.Meta(),
                            sideR, sideG, sideB, 235u
                        ));
                    }
                }
            }
        }
    }

    // 2. Run greedy 2D rectangle merger on topGrid & watGrid
    //    On DL1..DL5, split cleanly at x=32 / z=32 midpoint seams so 4-bit quadrant parent culling is 100% crisp!
    const bool splitQuadrants = (sec.key.detailLevel >= 1u);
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

    // 3. Budgeted 3D Crossed-Quad Flora Tufts on DL0 (strictly capped <= 256 extra quads / 3 KB per 64x64 section)
    if (enableProceduralFlora && sec.key.detailLevel == 0u) {
        const int32_t originX = sec.key.secX * static_cast<int32_t>(kSectionGridDim);
        const int32_t originZ = sec.key.secZ * static_cast<int32_t>(kSectionGridDim);
        uint32_t floraQuadsEmitted = 0u;
        constexpr uint32_t kMaxFloraQuadsPerSection = 256u;

        for (uint32_t z = 0u; z < kSectionGridDim && floraQuadsEmitted + 2u <= kMaxFloraQuadsPerSection; ++z) {
            for (uint32_t x = 0u; x < kSectionGridDim && floraQuadsEmitted + 2u <= kMaxFloraQuadsPerSection; ++x) {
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
                if ((h & 0xFFFFu) >= 3600u) continue; // ~5.5% of eligible grass cells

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
