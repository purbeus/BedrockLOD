#pragma once

#include "interop/BedrockHostApiV1.h"
#include "lod/LodTypes.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>

namespace bedrocklod::core {

inline std::atomic<const BedrockHostApiV2*>& HostVisualApiSlot() noexcept {
    static std::atomic<const BedrockHostApiV2*> sApi{ nullptr };
    return sApi;
}

inline void SetHostVisualProvider(const BedrockHostApiV2* apiV2) noexcept {
    HostVisualApiSlot().store(apiV2, std::memory_order_release);
}

struct BlockVisual {
    uint8_t r           = 128u;
    uint8_t g           = 128u;
    uint8_t b           = 128u;
    uint8_t flags       = 0u;   // kSpanFlag*
    uint8_t tintMode    = 0u;   // 0=none, 1=grass, 2=foliage, 3=water, 4=spruce, 5=birch
    uint8_t blockLight  = 0u;   // 0..15
    uint8_t meta        = 0u;   // low 7b: side-darken/hint, bit 7: kSpanMetaCoolLight
    uint8_t specialKind = 0u;   // 0=normal, 1=thinWarmEmitter, 2=thinCoolEmitter, 3=pinkPetals
};

struct BlockPaletteState {
    bool        hasLit       = false;
    bool        lit          = false;
    int8_t      snowHeight   = -1;   // 0..7 for snow_layer
    int16_t     legacyVal    = -1;   // legacy "val" TAG_Short when "states" absent
    std::string colorState;          // e.g. "red", "cyan", "silver"
    std::string variantState;        // e.g. "birch", "spruce", "granite", "red"
};

inline void GetDimensionSeaAndCeiling(int32_t dimId, int32_t& outSeaLevel, int32_t& outCeilingY, bool& outHasCeiling) noexcept {
    outSeaLevel   = (dimId == 1) ? 32 : 64;
    outCeilingY   = (dimId == 1) ? 127 : 319;
    outHasCeiling = (dimId == 1);
    if (const BedrockHostApiV2* api = HostVisualApiSlot().load(std::memory_order_acquire)) {
        if (api->GetDimensionInfo != nullptr) {
            BedrockHostDimensionInfoV2 info{};
            if (api->GetDimensionInfo(dimId, &info) != 0) {
                if (info.seaLevel >= -64 && info.seaLevel <= 320) outSeaLevel = info.seaLevel;
                outHasCeiling = ((info.flags & BEDROCK_DIM_FLAG_HAS_CEILING) != 0u);
                if (outHasCeiling && info.maxY > 0 && info.maxY <= 384) {
                    outCeilingY = info.maxY;
                }
            }
        }
    }
}

inline void GetActiveGrassSideRgb(uint8_t& outR, uint8_t& outG, uint8_t& outB) noexcept {
    outR = 134u; outG = 96u; outB = 67u;
    if (const BedrockHostApiV2* api = HostVisualApiSlot().load(std::memory_order_acquire)) {
        if (api->QueryBlockVisualByName != nullptr) {
            static std::atomic<uint32_t> sCachedEpoch{ 0xFFFFFFFFu };
            static std::atomic<uint32_t> sCachedSideRgb24{ 0u };
            const uint32_t curEp = (api->GetBlockVisualEpoch != nullptr) ? api->GetBlockVisualEpoch() : 0u;
            uint32_t rgb = sCachedSideRgb24.load(std::memory_order_relaxed);
            if (sCachedEpoch.load(std::memory_order_acquire) != curEp || rgb == 0u) {
                BedrockHostBlockVisualV2 hv{};
                if (api->QueryBlockVisualByName("grass_block", &hv) != 0 && hv.valid != 0u && hv.sideRgb24 != 0u) {
                    rgb = hv.sideRgb24;
                    sCachedSideRgb24.store(rgb, std::memory_order_relaxed);
                    sCachedEpoch.store(curEp, std::memory_order_release);
                }
            }
            if (rgb != 0u) {
                outR = static_cast<uint8_t>((rgb >> 16u) & 0xFFu);
                outG = static_cast<uint8_t>((rgb >> 8u)  & 0xFFu);
                outB = static_cast<uint8_t>( rgb         & 0xFFu);
            }
        }
    }
}

struct BiomeTint {
    uint8_t grassR = 145u, grassG = 189u, grassB = 89u;
    uint8_t folR   = 119u, folG   = 171u, folB   = 47u;
    uint8_t watR   = 63u,  watG   = 118u, watB   = 228u;
};

inline BiomeTint LookupBiomeTint(uint32_t biomeId) noexcept {
    if (const BedrockHostApiV2* api = HostVisualApiSlot().load(std::memory_order_acquire)) {
        if (api->QueryBiomeVisualById != nullptr && biomeId <= 0xFFFFu) {
            BedrockHostBiomeVisualV2 bv{};
            if (api->QueryBiomeVisualById(static_cast<uint16_t>(biomeId), &bv) != 0 && bv.grassRgb24 != 0u) {
                return {
                    static_cast<uint8_t>((bv.grassRgb24 >> 16u) & 0xFFu),
                    static_cast<uint8_t>((bv.grassRgb24 >> 8u)  & 0xFFu),
                    static_cast<uint8_t>( bv.grassRgb24         & 0xFFu),
                    static_cast<uint8_t>((bv.foliageRgb24 >> 16u) & 0xFFu),
                    static_cast<uint8_t>((bv.foliageRgb24 >> 8u)  & 0xFFu),
                    static_cast<uint8_t>( bv.foliageRgb24         & 0xFFu),
                    static_cast<uint8_t>((bv.waterRgb24 >> 16u) & 0xFFu),
                    static_cast<uint8_t>((bv.waterRgb24 >> 8u)  & 0xFFu),
                    static_cast<uint8_t>( bv.waterRgb24         & 0xFFu),
                };
            }
        }
    }
    switch (biomeId) {
    case 2u: case 17u: case 130u: // desert
        return { 191, 183, 85, 174, 164, 42, 50, 165, 152 };
    case 35u: case 36u: case 163u: case 164u: // savanna
        return { 191, 183, 85, 174, 164, 42, 44, 139, 156 };
    case 37u: case 38u: case 39u: case 165u: case 166u: case 167u: // badlands / mesa
        return { 144, 129, 77, 158, 129, 77, 78, 127, 129 };
    case 6u: case 134u: case 191u: // swamp / mangrove_swamp
        return { 106, 112, 57, 106, 112, 57, 76, 101, 89 };
    case 21u: case 22u: case 23u: case 149u: case 151u: case 168u: case 169u: // jungle / bamboo
        return { 89, 201, 60, 48, 187, 11, 20, 162, 197 };
    case 5u: case 19u: case 30u: case 31u: case 32u: case 33u: case 133u: case 158u: // taiga / snowy taiga
        return { 134, 183, 131, 104, 164, 100, 40, 112, 130 };
    case 12u: case 13u: case 140u: case 183u: case 184u: case 185u: case 186u: // snowy plains / grove / ice / peaks
        return { 128, 180, 151, 96, 161, 123, 57, 56, 201 };
    case 4u: case 18u: case 27u: case 28u: case 132u: // forest / birch / flower
        return { 121, 192, 90, 89, 174, 48, 63, 118, 228 };
    case 29u: case 157u: // dark forest
        return { 80, 122, 50, 89, 174, 48, 59, 108, 209 };
    case 182u: // meadow
        return { 131, 187, 109, 99, 169, 72, 14, 78, 207 };
    case 192u: // cherry_grove (Bedrock ID 192)
        return { 182, 219, 97, 182, 219, 97, 93, 183, 239 };
    case 193u: // pale_garden (Bedrock ID 193)
        return { 119, 130, 114, 135, 141, 118, 118, 136, 157 };
    case 0u: case 10u: case 24u: case 44u: case 45u: case 46u: case 47u: case 48u: case 49u: // oceans
        return { 142, 185, 113, 113, 167, 77, 45, 115, 210 };
    case 44u + 100u: case 45u + 100u:
        return { 142, 185, 113, 113, 167, 77, 67, 213, 238 };
    case 8u: case 178u: case 179u: case 180u: case 181u: // nether
        return { 144, 90, 72, 120, 72, 60, 144, 89, 87 };
    case 9u: // end
        return { 142, 185, 113, 113, 167, 77, 98, 82, 158 };
    default: // plains / river
        return { 145, 189, 89, 119, 171, 47, 63, 118, 228 };
    }
}

inline std::string NormalizeLegacyBlockName(std::string_view shortName, const BlockPaletteState* st) {
    if (st == nullptr) return std::string(shortName);

    static constexpr const char* kDyeColors[16] = {
        "white", "orange", "magenta", "light_blue", "yellow", "lime", "pink", "gray",
        "light_gray", "cyan", "purple", "blue", "brown", "green", "red", "black"
    };
    std::string color = st->colorState;
    if (color == "silver") color = "light_gray";
    if (color.empty() && st->legacyVal >= 0 && st->legacyVal < 16) {
        if (shortName == "wool" || shortName == "concrete" || shortName == "concrete_powder" ||
            shortName == "stained_hardened_clay" || shortName == "stained_glass" ||
            shortName == "stained_glass_pane" || shortName == "shulker_box") {
            color = kDyeColors[st->legacyVal];
        }
    }
    if (!color.empty()) {
        if (shortName == "wool")                  return color + "_wool";
        if (shortName == "concrete")              return color + "_concrete";
        if (shortName == "concrete_powder")       return color + "_concrete_powder";
        if (shortName == "stained_hardened_clay") return color + "_terracotta";
        if (shortName == "stained_glass")         return color + "_stained_glass";
        if (shortName == "stained_glass_pane")    return color + "_stained_glass_pane";
        if (shortName == "shulker_box")           return color + "_shulker_box";
    }

    const std::string& var = st->variantState;
    if (!var.empty()) {
        if (shortName == "leaves" || shortName == "leaves2") return var + "_leaves";
        if (shortName == "log" || shortName == "log2")       return var + "_log";
        if (shortName == "planks")                           return var + "_planks";
        if (shortName == "sand" && var == "red")             return "red_sand";
        if (shortName == "stone") {
            if (var == "granite" || var == "granite_smooth")   return "granite";
            if (var == "diorite" || var == "diorite_smooth")   return "diorite";
            if (var == "andesite" || var == "andesite_smooth") return "andesite";
        }
        if (shortName == "prismarine" && var == "dark")      return "dark_prismarine";
    }
    return std::string(shortName);
}

inline BlockVisual ClassifyBlockNameStatic(std::string_view fullName, const BlockPaletteState* state = nullptr) noexcept {
    // Strip "minecraft:" prefix if present
    if (fullName.size() > 10u && fullName.substr(0u, 10u) == "minecraft:") {
        fullName.remove_prefix(10u);
    }

    using namespace bedrocklod::lod;
    const uint8_t S = static_cast<uint8_t>(kSpanFlagSolid);
    const uint8_t W = static_cast<uint8_t>(kSpanFlagWater);
    const uint8_t F = static_cast<uint8_t>(kSpanFlagFoliage);
    const uint8_t E = static_cast<uint8_t>(kSpanFlagEmissive);
    const uint8_t C = kSpanMetaCoolLight;

    // Pink petals (cherry grove floral carpet): preserve ground height & stamp vivid 0xF4A7C1 pink tint
    if (fullName == "pink_petals") {
        return BlockVisual{ 244, 167, 193, 0u, 0u, 0u, 0u, 3u };
    }

    // Thick snow_layer (height >= 4 out of 0..7) acts as solid snow surface; thin snow layers stay non-structural
    if (fullName == "snow_layer") {
        if (state != nullptr && state->snowHeight >= 4) {
            return { 244, 250, 252, S, 0u, 0u, 0u, 0u };
        }
        return BlockVisual{ 0, 0, 0, 0, 0, 0, 0, 0 };
    }

    // Thin emitters: respect extinguished state on campfires!
    if (fullName == "soul_campfire") {
        if (state != nullptr && state->hasLit && !state->lit) return BlockVisual{ 0, 0, 0, 0, 0, 0, 0, 0 };
        return BlockVisual{ 115, 224, 255, 0u, 0u, 10u, C, 2u };
    }
    if (fullName == "campfire") {
        if (state != nullptr && state->hasLit && !state->lit) return BlockVisual{ 0, 0, 0, 0, 0, 0, 0, 0 };
        return BlockVisual{ 255, 186, 86, 0u, 0u, 15u, 0u, 1u };
    }
    if (fullName == "soul_torch" || fullName == "soul_wall_torch" || fullName == "soul_lantern" || fullName == "end_rod") {
        const uint8_t lvl = (fullName == "end_rod") ? 14u : ((fullName == "soul_lantern") ? 10u : 10u);
        return BlockVisual{ 115, 224, 255, 0u, 0u, lvl, C, 2u };
    }
    if (fullName == "torch" || fullName == "wall_torch" || fullName == "lantern") {
        const uint8_t lvl = (fullName == "lantern") ? 15u : 14u;
        return BlockVisual{ 255, 186, 86, 0u, 0u, lvl, 0u, 1u };
    }

    // Air / invisible / non-structural tiny plants
    if (fullName.empty() || fullName == "air" || fullName == "cave_air" || fullName == "void_air" ||
        fullName == "structure_void" || fullName == "barrier" || fullName == "light_block" ||
        fullName.find("light_block_") == 0u || fullName == "short_grass" || fullName == "tall_grass" ||
        fullName == "tallgrass" || fullName == "fern" || fullName == "large_fern" ||
        fullName == "deadbush" || fullName == "seagrass" || fullName == "kelp" ||
        fullName == "vine" || fullName == "glow_lichen" ||
        fullName == "rail" || fullName == "redstone_wire" ||
        fullName == "carpet" || fullName.find("_carpet") != std::string_view::npos ||
        fullName == "banner" || fullName.find("_banner") != std::string_view::npos ||
        fullName == "sign" || fullName == "wall_sign" || fullName == "standing_sign" || fullName.find("_sign") != std::string_view::npos ||
        fullName.find("_flower") != std::string_view::npos ||
        fullName == "dandelion" || fullName == "poppy" || fullName == "yellow_flower" ||
        fullName == "red_flower" || fullName == "double_plant" || fullName == "brown_mushroom" ||
        fullName == "red_mushroom" || fullName == "sapling" || fullName == "sugar_cane" ||
        fullName == "reeds" || fullName == "wheat" || fullName == "carrots" || fullName == "potatoes") {
        return BlockVisual{ 0, 0, 0, 0, 0, 0, 0, 0 };
    }

    // Water & fluids
    if (fullName == "water" || fullName == "flowing_water" || fullName == "bubble_column") {
        return { 60, 118, 224, W, 3u, 0u, 0u, 0u };
    }
    if (fullName == "lava" || fullName == "flowing_lava") {
        return { 244, 112, 28, static_cast<uint8_t>(S | E), 0u, 15u, 0u, 0u };
    }

    // State-aware lit blocks (NEVER mark unlit redstone_lamp, copper_bulb, or furnace as emissive!)
    if (fullName == "redstone_lamp") {
        if (state != nullptr && state->hasLit && state->lit) {
            return { 244, 206, 120, static_cast<uint8_t>(S | E), 0u, 15u, 0u, 0u };
        }
        return { 98, 62, 34, S, 0u, 0u, 0u, 0u };
    }
    if (fullName.find("copper_bulb") != std::string_view::npos) {
        if (state != nullptr && state->hasLit && state->lit) {
            return { 244, 186, 102, static_cast<uint8_t>(S | E), 0u, 15u, 0u, 0u };
        }
        if (fullName.find("oxidized") != std::string_view::npos)  return { 82, 162, 132, S, 0u, 0u, 0u, 0u };
        if (fullName.find("weathered") != std::string_view::npos) return { 108, 152, 112, S, 0u, 0u, 0u, 0u };
        return { 192, 108, 80, S, 0u, 0u, 0u, 0u };
    }
    if (fullName == "lit_furnace" || fullName == "lit_blast_furnace" || fullName == "lit_smoker") {
        return { 188, 126, 74, static_cast<uint8_t>(S | E), 0u, 13u, 0u, 0u };
    }
    if (fullName == "furnace" || fullName == "blast_furnace" || fullName == "smoker") {
        if (state != nullptr && state->hasLit && state->lit) {
            return { 188, 126, 74, static_cast<uint8_t>(S | E), 0u, 13u, 0u, 0u };
        }
        return { 114, 114, 116, S, 0u, 0u, 0u, 0u };
    }

    // Full-block emitters (directEmissive = kSpanFlagEmissive, blockLight4 = 15)
    if (fullName == "sea_lantern" || fullName == "beacon" || fullName == "pearlescent_froglight") {
        return { 176, 232, 240, static_cast<uint8_t>(S | E), 0u, 15u, C, 0u };
    }
    if (fullName == "crying_obsidian") {
        return { 112, 54, 198, static_cast<uint8_t>(S | E), 0u, 10u, C, 0u };
    }
    if (fullName == "glowstone" || fullName == "shroomlight" || fullName == "ochre_froglight" ||
        fullName == "verdant_froglight" || fullName == "lit_pumpkin" || fullName == "jack_o_lantern" ||
        fullName == "lit_redstone_lamp") {
        return { 244, 206, 120, static_cast<uint8_t>(S | E), 0u, 15u, 0u, 0u };
    }
    if (fullName == "magma") {
        return { 210, 84, 30, static_cast<uint8_t>(S | E), 0u, 15u, 0u, 0u };
    }

    // Grass / terrain surfaces
    if (fullName == "grass_block" || fullName == "grass") return { 145, 189, 89, S, 1u, 0u, 1u, 0u };
    if (fullName == "dirt" || fullName == "coarse_dirt" || fullName == "rooted_dirt") return { 134, 96, 67, S, 0u, 0u, 0u, 0u };
    if (fullName == "dirt_with_roots" || fullName == "farmland" || fullName == "grass_path" || fullName == "dirt_path") return { 148, 121, 65, S, 0u, 0u, 0u, 0u };
    if (fullName == "podzol") return { 116, 86, 46, S, 0u, 0u, 0u, 0u };
    if (fullName == "mycelium") return { 111, 99, 105, S, 0u, 0u, 0u, 0u };
    if (fullName == "mud" || fullName == "packed_mud" || fullName == "mud_bricks") return { 66, 62, 66, S, 0u, 0u, 0u, 0u };
    if (fullName == "moss_block" || fullName == "moss_carpet") return { 102, 134, 48, S, 0u, 0u, 0u, 0u };
    if (fullName == "clay") return { 158, 164, 176, S, 0u, 0u, 0u, 0u };

    // Sand / desert / snow / ice
    if (fullName == "sand" || fullName == "suspicious_sand") return { 219, 207, 163, S, 0u, 0u, 0u, 0u };
    if (fullName == "red_sand") return { 190, 102, 33, S, 0u, 0u, 0u, 0u };
    if (fullName.find("red_sandstone") != std::string_view::npos) return { 184, 96, 28, S, 0u, 0u, 0u, 0u };
    if (fullName.find("sandstone") != std::string_view::npos) return { 216, 203, 155, S, 0u, 0u, 0u, 0u };
    if (fullName == "snow" || fullName == "powder_snow") return { 244, 250, 252, S, 0u, 0u, 0u, 0u };
    if (fullName == "ice" || fullName == "frosted_ice") return { 145, 184, 245, S, 0u, 0u, 0u, 0u };
    if (fullName == "packed_ice") return { 141, 180, 250, S, 0u, 0u, 0u, 0u };
    if (fullName == "blue_ice") return { 116, 168, 253, S, 0u, 0u, 0u, 0u };
    if (fullName == "gravel" || fullName == "suspicious_gravel") return { 131, 127, 126, S, 0u, 0u, 0u, 0u };

    // Leaves & foliage
    if (fullName.find("leaves") != std::string_view::npos) {
        if (fullName.find("cherry") != std::string_view::npos)   return { 244, 167, 193, static_cast<uint8_t>(S | F), 0u, 0u, 0u, 0u };
        if (fullName.find("pale_oak") != std::string_view::npos) return { 135, 141, 118, static_cast<uint8_t>(S | F), 0u, 0u, 0u, 0u };
        if (fullName.find("spruce") != std::string_view::npos)   return { 97, 153, 97, static_cast<uint8_t>(S | F), 4u, 0u, 0u, 0u };
        if (fullName.find("birch") != std::string_view::npos)    return { 128, 167, 85, static_cast<uint8_t>(S | F), 5u, 0u, 0u, 0u };
        if (fullName.find("azalea") != std::string_view::npos)   return { 104, 146, 54, static_cast<uint8_t>(S | F), 0u, 0u, 0u, 0u };
        return { 119, 171, 47, static_cast<uint8_t>(S | F), 2u, 0u, 0u, 0u };
    }
    if (fullName == "cactus") return { 84, 130, 44, S, 0u, 0u, 0u, 0u };

    // Stone / rock / ores
    if (fullName == "stone" || fullName == "andesite" || fullName == "polished_andesite" || fullName == "smooth_stone" ||
        fullName == "cobblestone" || fullName == "stonebrick" || fullName.find("stone_brick") != std::string_view::npos ||
        fullName.find("cobblestone") != std::string_view::npos) {
        return { 126, 126, 126, S, 0u, 0u, 0u, 0u };
    }
    if (fullName == "mossy_cobblestone" || fullName == "mossy_stone_bricks") return { 108, 118, 96, S, 0u, 0u, 0u, 0u };
    if (fullName == "granite" || fullName == "polished_granite") return { 149, 103, 85, S, 0u, 0u, 0u, 0u };
    if (fullName == "diorite" || fullName == "polished_diorite" || fullName == "calcite") return { 206, 206, 208, S, 0u, 0u, 0u, 0u };
    if (fullName == "tuff" || fullName.find("tuff") != std::string_view::npos) return { 108, 109, 102, S, 0u, 0u, 0u, 0u };
    if (fullName.find("deepslate") != std::string_view::npos || fullName == "bedrock") return { 72, 72, 76, S, 0u, 0u, 0u, 0u };
    if (fullName == "dripstone_block") return { 134, 107, 92, S, 0u, 0u, 0u, 0u };
    if (fullName == "obsidian") return { 28, 22, 42, S, 0u, 0u, 0u, 0u };
    if (fullName.find("_ore") != std::string_view::npos) return { 118, 118, 120, S, 0u, 0u, 0u, 0u };

    // Wood / logs / planks
    if (fullName.find("birch") != std::string_view::npos)    return { 204, 192, 152, S, 0u, 0u, 0u, 0u };
    if (fullName.find("spruce") != std::string_view::npos)   return { 106, 78, 48, S, 0u, 0u, 0u, 0u };
    if (fullName.find("dark_oak") != std::string_view::npos) return { 68, 46, 26, S, 0u, 0u, 0u, 0u };
    if (fullName.find("acacia") != std::string_view::npos)   return { 168, 92, 52, S, 0u, 0u, 0u, 0u };
    if (fullName.find("jungle") != std::string_view::npos)   return { 156, 114, 78, S, 0u, 0u, 0u, 0u };
    if (fullName.find("mangrove") != std::string_view::npos) return { 118, 56, 48, S, 0u, 0u, 0u, 0u };
    if (fullName.find("cherry") != std::string_view::npos)   return { 224, 174, 170, S, 0u, 0u, 0u, 0u };
    if (fullName.find("crimson") != std::string_view::npos)  return { 126, 42, 62, S, 0u, 0u, 0u, 0u };
    if (fullName.find("warped") != std::string_view::npos)   return { 42, 124, 122, S, 0u, 0u, 0u, 0u };
    if (fullName.find("bamboo") != std::string_view::npos)   return { 196, 178, 86, S, 0u, 0u, 0u, 0u };
    if (fullName.find("log") != std::string_view::npos || fullName.find("wood") != std::string_view::npos) return { 108, 86, 56, S, 0u, 0u, 0u, 0u };
    if (fullName.find("planks") != std::string_view::npos || fullName.find("oak") != std::string_view::npos) return { 162, 130, 78, S, 0u, 0u, 0u, 0u };

    // Nether & End blocks
    if (fullName == "netherrack") return { 102, 42, 42, S, 0u, 0u, 0u, 0u };
    if (fullName == "crimson_nylium") return { 132, 34, 42, S, 0u, 0u, 0u, 0u };
    if (fullName == "warped_nylium") return { 42, 114, 102, S, 0u, 0u, 0u, 0u };
    if (fullName == "soul_sand" || fullName == "soul_soil") return { 82, 62, 50, S, 0u, 0u, 0u, 0u };
    if (fullName.find("basalt") != std::string_view::npos || fullName.find("blackstone") != std::string_view::npos) return { 58, 56, 62, S, 0u, 0u, 0u, 0u };
    if (fullName == "nether_brick" || fullName.find("nether_brick") != std::string_view::npos) return { 52, 26, 30, S, 0u, 0u, 0u, 0u };
    if (fullName == "end_stone" || fullName == "end_bricks") return { 218, 222, 158, S, 0u, 0u, 0u, 0u };
    if (fullName.find("purpur") != std::string_view::npos) return { 168, 122, 168, S, 0u, 0u, 0u, 0u };

    // Architectural / City blocks (Greenfield, villages, concrete, terracotta, brick, glass, wool)
    if (fullName.find("brick") != std::string_view::npos) return { 150, 96, 82, S, 0u, 0u, 0u };
    if (fullName.find("quartz") != std::string_view::npos) return { 236, 232, 224, S, 0u, 0u, 0u };
    if (fullName.find("prismarine") != std::string_view::npos) return { 98, 156, 148, S, 0u, 0u, 0u };
    if (fullName.find("copper") != std::string_view::npos) {
        if (fullName.find("oxidized") != std::string_view::npos) return { 82, 162, 132, S, 0u, 0u, 0u };
        if (fullName.find("weathered") != std::string_view::npos) return { 108, 152, 112, S, 0u, 0u, 0u };
        return { 192, 108, 80, S, 0u, 0u, 0u };
    }
    if (fullName.find("iron") != std::string_view::npos) return { 216, 216, 216, S, 0u, 0u, 0u };
    if (fullName.find("gold") != std::string_view::npos) return { 244, 206, 62, S, 0u, 0u, 0u };
    if (fullName.find("glass") != std::string_view::npos) return { 168, 200, 218, S, 0u, 0u, 0u };

    // Colored concrete / wool / terracotta
    auto colorPrefix = [&](uint8_t& r, uint8_t& g, uint8_t& b) -> bool {
        if (fullName.find("white") != std::string_view::npos)      { r = 228; g = 230; b = 232; return true; }
        if (fullName.find("light_gray") != std::string_view::npos || fullName.find("silver") != std::string_view::npos) { r = 154; g = 154; b = 150; return true; }
        if (fullName.find("gray") != std::string_view::npos)       { r = 74;  g = 78;  b = 82;  return true; }
        if (fullName.find("black") != std::string_view::npos)      { r = 34;  g = 36;  b = 40;  return true; }
        if (fullName.find("brown") != std::string_view::npos)      { r = 114, g = 74,  b = 46;  return true; }
        if (fullName.find("red") != std::string_view::npos)        { r = 162, g = 52,  b = 46;  return true; }
        if (fullName.find("orange") != std::string_view::npos)     { r = 216, g = 114, b = 38;  return true; }
        if (fullName.find("yellow") != std::string_view::npos)     { r = 232, g = 196, b = 52;  return true; }
        if (fullName.find("lime") != std::string_view::npos)       { r = 112, g = 184, b = 46;  return true; }
        if (fullName.find("green") != std::string_view::npos)      { r = 84,  g = 112, b = 44;  return true; }
        if (fullName.find("cyan") != std::string_view::npos)       { r = 36,  g = 136, b = 148; return true; }
        if (fullName.find("light_blue") != std::string_view::npos) { r = 82,  g = 168, b = 216; return true; }
        if (fullName.find("blue") != std::string_view::npos)       { r = 54,  g = 68,  b = 156; return true; }
        if (fullName.find("purple") != std::string_view::npos)     { r = 122, g = 52,  b = 168; return true; }
        if (fullName.find("magenta") != std::string_view::npos)    { r = 184, g = 68,  b = 172; return true; }
        if (fullName.find("pink") != std::string_view::npos)       { r = 224, g = 134, b = 164; return true; }
        return false;
    };
    if (fullName.find("terracotta") != std::string_view::npos || fullName == "hardened_clay" || fullName == "stained_hardened_clay") {
        uint8_t r = 152, g = 94, b = 68;
        if (colorPrefix(r, g, b)) {
            // Terracotta is warmer/more muted than concrete
            r = static_cast<uint8_t>((int(r) * 2 + 152) / 3);
            g = static_cast<uint8_t>((int(g) * 2 + 94) / 3);
            b = static_cast<uint8_t>((int(b) * 2 + 68) / 3);
        }
        return { r, g, b, S, 0u, 0u, 0u };
    }
    if (fullName.find("concrete") != std::string_view::npos || fullName.find("wool") != std::string_view::npos) {
        uint8_t r = 180, g = 180, b = 180;
        colorPrefix(r, g, b);
        return { r, g, b, S, 0u, 0u, 0u };
    }
    if (fullName.find("anvil") != std::string_view::npos || fullName == "cauldron" || fullName == "hopper") {
        return { 68, 68, 72, S, 0u, 0u, 0u };
    }
    if (fullName == "bell") return { 238, 198, 68, S, 0u, 0u, 0u };
    if (fullName == "grindstone") return { 142, 138, 132, S, 0u, 0u, 0u };
    if (fullName == "decorated_pot") return { 136, 78, 56, S, 0u, 0u, 0u, 0u };
    if (fullName.find("shulker_box") != std::string_view::npos) {
        uint8_t r = 148, g = 104, b = 148;
        colorPrefix(r, g, b);
        return { r, g, b, S, 0u, 0u, 0u, 0u };
    }
    if (fullName == "lectern" || fullName == "composter" || fullName.find("chest") != std::string_view::npos ||
        fullName == "scaffolding") {
        if (fullName == "ender_chest") return { 38, 48, 58, S, 0u, 0u, 0u, 0u };
        return { 156, 122, 74, S, 0u, 0u, 0u, 0u };
    }
    if (fullName == "lightning_rod") return { 186, 108, 78, S, 0u, 0u, 0u, 0u };

    // Default solid block fallback (neutral stone-tan)
    return { 136, 134, 128, S, 0u, 0u, 0u, 0u };
}

inline BlockVisual ClassifyBlockName(std::string_view fullName, const BlockPaletteState* state = nullptr) noexcept {
    std::string_view shortName = fullName;
    if (shortName.size() > 10u && shortName.substr(0u, 10u) == "minecraft:") {
        shortName.remove_prefix(10u);
    }
    std::string normalized;
    if (state != nullptr && (!state->colorState.empty() || !state->variantState.empty() || state->legacyVal >= 0)) {
        normalized = NormalizeLegacyBlockName(shortName, state);
        shortName  = normalized;
    }

    BlockVisual base = ClassifyBlockNameStatic(shortName, state);
    if (base.flags == 0u || base.specialKind != 0u) return base; // Air / thin emitters / pink_petals keep static behavior
    if (const BedrockHostApiV2* api = HostVisualApiSlot().load(std::memory_order_acquire)) {
        if (api->QueryBlockVisualByName != nullptr && !shortName.empty() && shortName.size() < 96u) {
            char nameBuf[96]{};
            std::memcpy(nameBuf, shortName.data(), shortName.size());
            nameBuf[shortName.size()] = '\0';
            BedrockHostBlockVisualV2 hv{};
            if (api->QueryBlockVisualByName(nameBuf, &hv) != 0 && hv.valid != 0u && hv.topRgb24 != 0u) {
                // Adopt exact active resource-pack RGB, flags, and blockLight4 from canonical BlockVisualRegistry!
                if (hv.tintMode == 0u || base.tintMode == 0u) {
                    base.r = static_cast<uint8_t>((hv.topRgb24 >> 16u) & 0xFFu);
                    base.g = static_cast<uint8_t>((hv.topRgb24 >> 8u)  & 0xFFu);
                    base.b = static_cast<uint8_t>( hv.topRgb24         & 0xFFu);
                    if (hv.tintMode == 0u) base.tintMode = 0u;
                }
                if ((hv.flags & BEDROCK_SPAN_FLAG_FOLIAGE) != 0u) base.flags |= static_cast<uint8_t>(bedrocklod::lod::kSpanFlagFoliage);
                if ((hv.flags & BEDROCK_SPAN_FLAG_GRASS_SIDE) != 0u && base.meta == 0u) base.meta = 1u;
                if ((hv.flags & BEDROCK_SPAN_FLAG_COOL_LIGHT) != 0u) base.meta |= bedrocklod::lod::kSpanMetaCoolLight;
                const bool stateExplicitlyUnlit = (state != nullptr && state->hasLit && !state->lit);
                if (!stateExplicitlyUnlit && hv.blockLight4 > base.blockLight) {
                    base.blockLight = hv.blockLight4;
                    if ((hv.flags & BEDROCK_SPAN_FLAG_EMISSIVE) != 0u) {
                        base.flags |= static_cast<uint8_t>(bedrocklod::lod::kSpanFlagEmissive);
                    }
                }
            }
        }
    }
    return base;
}

inline void ApplyBiomeTint(const BlockVisual& bv, uint32_t biomeId, uint8_t& outR, uint8_t& outG, uint8_t& outB) noexcept {
    if (bv.tintMode == 0u) {
        outR = bv.r; outG = bv.g; outB = bv.b;
        return;
    }
    const BiomeTint bt = LookupBiomeTint(biomeId);
    // Multiply biome colormap by vanilla grayscale texture luminance (grass_top ~0.78, oak_leaves ~0.62,
    // spruce_leaves ~0.58, birch_leaves ~0.66) so distant LOD grass & canopies match VibrantPT native albedo 1:1!
    if (bv.tintMode == 1u) {
        outR = static_cast<uint8_t>((static_cast<uint32_t>(bt.grassR) * 199u) / 255u);
        outG = static_cast<uint8_t>((static_cast<uint32_t>(bt.grassG) * 199u) / 255u);
        outB = static_cast<uint8_t>((static_cast<uint32_t>(bt.grassB) * 199u) / 255u);
    } else if (bv.tintMode == 2u) {
        outR = static_cast<uint8_t>((static_cast<uint32_t>(bt.folR) * 158u) / 255u);
        outG = static_cast<uint8_t>((static_cast<uint32_t>(bt.folG) * 158u) / 255u);
        outB = static_cast<uint8_t>((static_cast<uint32_t>(bt.folB) * 158u) / 255u);
    } else if (bv.tintMode == 3u) {
        outR = bt.watR; outG = bt.watG; outB = bt.watB;
    } else if (bv.tintMode == 4u) {
        outR = 56u; outG = 89u; outB = 56u; // spruce (97,153,97) * 0.58 texture luminance
    } else if (bv.tintMode == 5u) {
        outR = 84u; outG = 110u; outB = 56u; // birch (128,167,85) * 0.66 texture luminance
    } else {
        outR = bv.r; outG = bv.g; outB = bv.b;
    }
}

} // namespace bedrocklod::core
