#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <mutex>

namespace bedrocklod::core {

enum class VramTier : uint32_t {
    Desktop8GBPlus = 0u,
    LowVram4GB     = 1u,
};

enum class StandalonePipelineMode : uint32_t {
    None           = 0u,
    VibrantVisuals = 1u,
    SimpleFancy    = 2u,
};

struct StandaloneModeInfo {
    StandalonePipelineMode pipelineMode      = StandalonePipelineMode::None;
    uint32_t               colorFormat       = 0u; // DXGI_FORMAT
    uint32_t               depthFormat       = 0u; // DXGI_FORMAT
    uint32_t               targetW           = 0u;
    uint32_t               targetH           = 0u;
    bool                   runningUnderWine  = false;
    bool                   isRadvOrDeck      = false;
    bool                   handheldSuggested = false;
    char                   adapterName[64]{};
};

struct BedrockLodSettings {
    bool  enabled                  = true;
    int   lodRenderDistanceChunks  = 0;     // 0=Auto (128 on 4GB tier, 256 on Desktop), else 32..512
    int   nativeDistOverrideChunks = 0;     // 0=Auto-detect R_native, else 6..64
    bool  enableDistantShadows     = true;  // ON by default (2-tier: texel-snapped D16 + 512^2 heightfield)
    float distantShadowStrength    = 0.72f; // [0.0..1.0]
    float fogDensityScale          = 1.00f; // [0.0..2.5]
    float fadeWidthChunks          = 1.50f; // [0.5..4.0] radial IGN crossfade band
    float standaloneExposure       = 0.25f; // [0.05..1.50] Standalone Vibrant Visuals pre-exposed linear HDR scale
    bool  enableBackgroundSeeder   = true;  // Live-safe read-only LevelDB seeder
    bool  enableHostWorldGen       = true;  // Ahead-of-time 1:1 Mojang WorldGenerator via BedrockInjector.dll
    int   hostGenCacheCapMb        = 0;     // 0=Auto (128MB on 4GB tier, 512MB Desktop), else 32..2048
    bool  hideNetherCeiling           = false; // F9 instant toggle: hides Nether ceiling spans (meta8 bit 6)
    bool  simulate4GbLaptopMode       = false; // Forces LowVram4GB budgets on desktop hardware
    bool  handheld15W                 = false; // Steam Deck / 15W handheld preset (128ch, 64MB arena, 1024^2 D16 shadows)

    // Visuals & Atmosphere (all live-toggleable in F9, atomically persisted)
    bool  enableLodWaterRipples       = true;  // Dual-scroll animated wave normals on distant water
    bool  enableLodWaterDepthAbsorption = true;// Physical depth absorption & shoreline sparkle
    bool  enableLodWaterReflections   = true;  // Distant terrain + cloud reflections on LOD water (0 MB extra VRAM)
    bool  enableProceduralFlora       = true;  // Procedural biome grass sheen & wildflower flecks
    bool  enableMicroSurfaceDetail    = true;  // Cliff strata, sand ripples, snow sparkle, canopy dappling
    bool  enableGeneratedTrees        = true;  // Species-accurate Overworld trees on generated sections
    bool  enableDimensionFlora        = true;  // Nether crimson/warped fungi, basalt spires & End chorus
    bool  enableDistantEmissiveGlow   = true;  // Calibrated night/twilight distant emissive bloom headroom
    bool  enableCloudShadows          = true;  // Synchronized procedural cloud shadows across horizon
    bool  enablePlanetaryCurvature    = false; // Optional planetary horizon drop (OFF by default)
    float planetaryCurvatureStrength  = 1.00f; // [0.0..3.0] -> k = 1.8e-5 * strength
};

struct LodTelemetry {
    uint32_t vramTier              = 0u;    // 0=Desktop, 1=LowVram4GB
    uint32_t lodVramUsedMb         = 0u;
    uint32_t lodVramCapMb          = 384u;
    uint32_t dxgiLocalUsedMb       = 0u;
    uint32_t dxgiLocalBudgetMb     = 0u;
    uint32_t activeQuads           = 0u;
    uint32_t renderedSections      = 0u;
    uint32_t totalCandidateSections = 0u;
    uint32_t culledSections        = 0u;
    uint32_t cachedSections        = 0u;
    uint32_t cachedGenSections     = 0u;
    uint32_t dbQueueDepth          = 0u;
    uint32_t hostGenQueueDepth     = 0u;
    uint32_t seederQueueDepth      = 0u;
    uint32_t seededChunksTotal     = 0u;
    float    detectedNativeChunks  = 16.0f;
    float    targetLodChunks       = 256.0f;
    double   rasterMs              = 0.0;
    double   gpuTotalMs            = 0.0;
    double   shadowMs              = 0.0;
    double   compMs                = 0.0;
    double   cpuSubmitMs           = 0.0;
    bool     interopWithVibrantPt  = false;
    bool     shadowMapUpdatedFrame = false;
    int32_t  activeDimensionId     = 0;
    uint32_t mrtW                  = 0u;
    uint32_t mrtH                  = 0u;
    uint32_t swapW                 = 0u;
    uint32_t swapH                 = 0u;
    bool     hostApiConnected      = false;
    uint32_t hostGenSamplerMask    = 0u;
    int32_t  hostGeneratorType     = -1;
    int64_t  hostWorldSeed         = 0ll;
    char     hostWorldName[64]{};
};

void ApplyHandheld15WPreset(BedrockLodSettings& s) noexcept;

class SettingsManager {
public:
    static SettingsManager& Instance() noexcept;

    void Initialize() noexcept;
    [[nodiscard]] BedrockLodSettings Snapshot() const noexcept;
    void Update(const BedrockLodSettings& next, bool saveToDisk = true) noexcept;
    void ApplyHandheld15WPreset(bool enable, bool saveToDisk = true) noexcept;
    bool Save() const noexcept;

    [[nodiscard]] LodTelemetry Telemetry() const noexcept;
    void SetTelemetry(const LodTelemetry& t) noexcept;

    void DetectRuntimeEnvironment(const wchar_t* adapterDescOpt = nullptr) noexcept;
    void SetStandaloneModeInfo(
        StandalonePipelineMode mode,
        uint32_t               colorFmt,
        uint32_t               depthFmt,
        uint32_t               width,
        uint32_t               height
    ) noexcept;
    [[nodiscard]] StandaloneModeInfo GetStandaloneModeInfo() const noexcept;

    [[nodiscard]] VramTier ResolveActiveVramTier(uint64_t dedicatedVramBytes, uint32_t hostTierHint = 0u) const noexcept;
    [[nodiscard]] int EffectiveLodChunks(const BedrockLodSettings& s, VramTier tier) const noexcept;

private:
    SettingsManager() = default;

    mutable std::mutex    mMutex;
    BedrockLodSettings    mSettings{};
    LodTelemetry          mTelemetry{};
    StandaloneModeInfo    mStandaloneInfo{};
    std::filesystem::path mSettingsPath;
};

} // namespace bedrocklod::core
