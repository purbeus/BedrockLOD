#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <unordered_map>

namespace bedrocklod::bedrock {

struct BedrockStructOffsets {
    uint32_t lrcCameraPos         = 1620u;
    uint32_t lrcWorldSpaceCamera  = 1856u;
    uint32_t lrcDimension         = 2448u;
    uint32_t vrdCameraPos         = 0u;
    uint32_t vrdIsShadowPass      = 135u;
    uint32_t camViewMatrixStack   = 0u;
    uint32_t camProjMatrixStack   = 128u;
    uint32_t camPosition          = 292u;
    uint32_t camAspectRatio       = 304u;
    uint32_t camFov               = 308u;
    uint32_t camZNear             = 312u;
    uint32_t camZFar              = 316u;
    uint32_t dimLevel             = 192u;
    uint32_t dimChunkSource       = 472u;
    uint32_t dimWeather           = 488u;
    uint32_t dimGetDimIdVidx      = 3u;
    uint32_t weatherRainLevel     = 56u;
    uint32_t weatherLightning     = 68u;
    uint32_t rcbLocalSource       = 40u;
    uint32_t rcgPosition          = 52u;
    uint32_t csGetExistingChunkVidx = 3u;
    uint32_t lcMin                = 96u;
    uint32_t lcMax                = 108u;
    uint32_t lcSubChunks          = 552u;
    uint32_t lcSubChunkSize       = 104u;
    uint32_t subBlocksReadPtr     = 48u;
    uint32_t storageGetElementVidx = 3u;
    uint32_t blockType            = 104u;
    uint32_t blockTypeNameInfo    = 152u;
    uint32_t blockTypeFullNameOff = 88u;
    uint32_t levelGetTimeVidx     = 133u;
};

class BedrockOffsets {
public:
    bool Load(const std::filesystem::path& modDir) noexcept;

    [[nodiscard]] bool IsVerified() const noexcept { return mVerified; }
    [[nodiscard]] const std::string& HostPeKey() const noexcept { return mPeKey; }
    [[nodiscard]] uintptr_t ResolveVA(const char* symbolName) const noexcept;
    [[nodiscard]] const BedrockStructOffsets& Structs() const noexcept { return mStructs; }

private:
    uintptr_t                               mModuleBase = 0u;
    std::string                             mPeKey;
    bool                                    mVerified   = false;
    std::unordered_map<std::string, uint64_t> mRvas;
    BedrockStructOffsets                    mStructs{};
};

} // namespace bedrocklod::bedrock
