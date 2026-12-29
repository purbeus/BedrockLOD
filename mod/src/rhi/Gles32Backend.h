#pragma once

#include "rhi/ILodBackend.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace bedrocklod::rhi {

// ============================================================================
// Portable Khronos GLES 3.2 & EGL Types (Zero Hard Dependency on Desktop GL)
// ============================================================================
using GlEnum      = uint32_t;
using GlBoolean   = uint8_t;
using GlBitfield  = uint32_t;
using GlInt       = int32_t;
using GlUint      = uint32_t;
using GlSizei     = int32_t;
using GlFloat     = float;
using GlChar      = char;
using GlSizeiptr  = ptrdiff_t;
using GlIntptr    = ptrdiff_t;

using EglDisplay  = void*;
using EglSurface  = void*;
using EglContext  = void*;
using EglBoolean  = uint32_t;

// Exact 352-byte std140 mirror of bedrocklod::render::LodFrameCBData
struct alignas(16) GlesFrameCBData {
    float    viewProj[16]{};
    float    sunViewProj[16]{};
    float    camPos[4]{};
    float    sunDir[4]{};
    float    sunRadiance[4]{};
    float    skyZenith[4]{};
    float    skyHorizon[4]{};
    float    shadowParams[4]{};
    float    clipmapParams[4]{};
    uint32_t flagsAndDim[4]{};
    float    cloudParams[4]{};
    float    visualParamsA[4]{};
    uint32_t visualFlags[4]{};
    float    shadowOrigin[4]{};
    int32_t  nativeMaskParams[4]{};
    float    interopScaleParams[4]{};
};
static_assert(sizeof(GlesFrameCBData) == 352u, "GlesFrameCBData must be exactly 352 bytes");

struct alignas(16) GlesSectionCBData {
    int32_t  originX         = 0;
    int32_t  originYAndFlags = 0; // bits 0..3 = quadrant coveredMask, bit 4 = parent fallback
    int32_t  originZ         = 0;
    uint32_t meta            = 0u; // low 8 bits = blockStep, upper 24 bits = quadStartIndex
};
static_assert(sizeof(GlesSectionCBData) == 16u, "GlesSectionCBData must be exactly 16 bytes");

struct alignas(16) GlesCompositeCBData {
    float    compParams[4]{}; // x=fadeStart, y=fadeEnd, z=maxLodDist, w=fogDensity
    float    fogColor[4]{};   // rgb=linear fogColor, a=nearPlane
    uint32_t sizes[4]{};      // x=width, y=height, z=flags(bit0=reverseZ, bit1=sampleNativeColorTex), w=farPlaneBits
};
static_assert(sizeof(GlesCompositeCBData) == 48u, "GlesCompositeCBData must be exactly 48 bytes");

/// MobileBudget caps for Android ARM64 (Adreno / Mali / ANGLE) and Linux mcpelauncher.
struct MobileBudget {
    static constexpr uint32_t kMinQuadArenaBytes = 32u * 1024u * 1024u; // 32 MB floor
    static constexpr uint32_t kDefQuadArenaBytes = 40u * 1024u * 1024u; // 40 MB default
    static constexpr uint32_t kMaxQuadArenaBytes = 48u * 1024u * 1024u; // 48 MB mobile cap

    uint32_t quadArenaBytes              = kDefQuadArenaBytes; // 32..48 MB SSBO quad arena
    uint32_t heightClipDim               = 512u;               // 512^2 R16F heightfield + RGBA8 color clipmap
    uint32_t shadowMapRes                = 1024u;              // 1024^2 D16 amortized Tier-1 shadow map
    uint32_t nativeMaskDim               = 128u;               // 128^2 R32UI native chunk mask
    uint32_t maxUploadsPerFrame          = 16u;                // Bounded per-frame upload count
    uint32_t shadowRefreshIntervalFrames = 8u;                 // Amortize shadow redraws over N frames
    bool     enableShadowMap             = true;               // Optional Tier-1 D16 shadow pass

    [[nodiscard]] MobileBudget Clamped() const noexcept {
        MobileBudget b = *this;
        if (b.quadArenaBytes < kMinQuadArenaBytes) b.quadArenaBytes = kMinQuadArenaBytes;
        if (b.quadArenaBytes > kMaxQuadArenaBytes) b.quadArenaBytes = kMaxQuadArenaBytes;
        if (b.heightClipDim < 256u) b.heightClipDim = 256u;
        if (b.heightClipDim > 512u) b.heightClipDim = 512u;
        if (b.shadowMapRes < 512u) b.shadowMapRes = 512u;
        if (b.shadowMapRes > 1024u) b.shadowMapRes = 1024u;
        if (b.nativeMaskDim == 0u) b.nativeMaskDim = 128u;
        if (b.maxUploadsPerFrame == 0u) b.maxUploadsPerFrame = 8u;
        if (b.shadowRefreshIntervalFrames == 0u) b.shadowRefreshIntervalFrames = 1u;
        return b;
    }
};

struct GlesDrawSectionItem {
    uint64_t sectionHash     = 0ull;
    int32_t  originX         = 0;
    int32_t  originZ         = 0;
    uint32_t blockStep       = 1u;
    uint32_t coveredMask     = 0u; // 4-bit quadrant cull mask (0..15)
    bool     isFallback      = false;
};

struct GlesCompositeParams {
    float    fadeStartBlocks = 96.0f;
    float    fadeEndBlocks   = 128.0f;
    float    maxLodDistBlocks = 1536.0f;
    float    fogDensity      = 0.00045f;
    float    fogColor[3]{ 0.55f, 0.72f, 0.92f };
    float    nearPlane       = 0.05f;
    float    farPlane        = 2048.0f;
    GlUint   nativeColorTex  = 0u; // Optional: if non-zero & targetFbo != 0, samples native color texture directly
    GlUint   targetFbo       = 0u; // 0 = default swapchain FBO, or intercepted Simple-mode FBO
};

/// Dynamic EGL / GLES 3.2 function pointer table (resolved via eglGetProcAddress / dlsym).
struct Gles32ProcTable {
    bool loaded = false;

    using PFN_eglGetProcAddress  = void* (*)(const char*);
    using PFN_eglQuerySurface    = EglBoolean (*)(EglDisplay, EglSurface, GlInt, GlInt*);
    using PFN_eglGetCurrentContext = EglContext (*)(void);
    using PFN_eglSwapBuffers     = EglBoolean (*)(EglDisplay, EglSurface);

    PFN_eglGetProcAddress    eglGetProcAddress    = nullptr;
    PFN_eglQuerySurface      eglQuerySurface      = nullptr;
    PFN_eglGetCurrentContext eglGetCurrentContext = nullptr;
    PFN_eglSwapBuffers       eglSwapBuffers       = nullptr;

    void (*glGetIntegerv)(GlEnum, GlInt*) = nullptr;
    void (*glGetBooleanv)(GlEnum, GlBoolean*) = nullptr;
    GlBoolean (*glIsEnabled)(GlEnum) = nullptr;
    GlEnum (*glGetError)(void) = nullptr;
    const uint8_t* (*glGetString)(GlEnum) = nullptr;

    void (*glEnable)(GlEnum) = nullptr;
    void (*glDisable)(GlEnum) = nullptr;
    void (*glViewport)(GlInt, GlInt, GlSizei, GlSizei) = nullptr;
    void (*glScissor)(GlInt, GlInt, GlSizei, GlSizei) = nullptr;
    void (*glDepthMask)(GlBoolean) = nullptr;
    void (*glDepthFunc)(GlEnum) = nullptr;
    void (*glColorMask)(GlBoolean, GlBoolean, GlBoolean, GlBoolean) = nullptr;
    void (*glCullFace)(GlEnum) = nullptr;
    void (*glFrontFace)(GlEnum) = nullptr;
    void (*glBlendFunc)(GlEnum, GlEnum) = nullptr;
    void (*glPolygonOffset)(GlFloat, GlFloat) = nullptr;
    void (*glClearColor)(GlFloat, GlFloat, GlFloat, GlFloat) = nullptr;
    void (*glClearDepthf)(GlFloat) = nullptr;
    void (*glClear)(GlBitfield) = nullptr;

    void (*glGenBuffers)(GlSizei, GlUint*) = nullptr;
    void (*glDeleteBuffers)(GlSizei, const GlUint*) = nullptr;
    void (*glBindBuffer)(GlEnum, GlUint) = nullptr;
    void (*glBindBufferBase)(GlEnum, GlUint, GlUint) = nullptr;
    void (*glBufferData)(GlEnum, GlSizeiptr, const void*, GlEnum) = nullptr;
    void (*glBufferSubData)(GlEnum, GlIntptr, GlSizeiptr, const void*) = nullptr;
    void (*glMemoryBarrier)(GlBitfield) = nullptr;

    void (*glGenVertexArrays)(GlSizei, GlUint*) = nullptr;
    void (*glDeleteVertexArrays)(GlSizei, const GlUint*) = nullptr;
    void (*glBindVertexArray)(GlUint) = nullptr;

    void (*glGenTextures)(GlSizei, GlUint*) = nullptr;
    void (*glDeleteTextures)(GlSizei, const GlUint*) = nullptr;
    void (*glActiveTexture)(GlEnum) = nullptr;
    void (*glBindTexture)(GlEnum, GlUint) = nullptr;
    void (*glTexParameteri)(GlEnum, GlEnum, GlInt) = nullptr;
    void (*glTexImage2D)(GlEnum, GlInt, GlInt, GlSizei, GlSizei, GlInt, GlEnum, GlEnum, const void*) = nullptr;
    void (*glTexSubImage2D)(GlEnum, GlInt, GlInt, GlInt, GlSizei, GlSizei, GlEnum, GlEnum, const void*) = nullptr;

    void (*glGenRenderbuffers)(GlSizei, GlUint*) = nullptr;
    void (*glDeleteRenderbuffers)(GlSizei, const GlUint*) = nullptr;
    void (*glBindRenderbuffer)(GlEnum, GlUint) = nullptr;
    void (*glRenderbufferStorage)(GlEnum, GlEnum, GlSizei, GlSizei) = nullptr;

    void (*glGenFramebuffers)(GlSizei, GlUint*) = nullptr;
    void (*glDeleteFramebuffers)(GlSizei, const GlUint*) = nullptr;
    void (*glBindFramebuffer)(GlEnum, GlUint) = nullptr;
    void (*glFramebufferTexture2D)(GlEnum, GlEnum, GlEnum, GlUint, GlInt) = nullptr;
    void (*glFramebufferRenderbuffer)(GlEnum, GlEnum, GlEnum, GlUint) = nullptr;
    void (*glDrawBuffers)(GlSizei, const GlEnum*) = nullptr;
    GlEnum (*glCheckFramebufferStatus)(GlEnum) = nullptr;

    GlUint (*glCreateShader)(GlEnum) = nullptr;
    void (*glDeleteShader)(GlUint) = nullptr;
    void (*glShaderSource)(GlUint, GlSizei, const GlChar* const*, const GlInt*) = nullptr;
    void (*glCompileShader)(GlUint) = nullptr;
    void (*glGetShaderiv)(GlUint, GlEnum, GlInt*) = nullptr;
    void (*glGetShaderInfoLog)(GlUint, GlSizei, GlSizei*, GlChar*) = nullptr;

    GlUint (*glCreateProgram)(void) = nullptr;
    void (*glDeleteProgram)(GlUint) = nullptr;
    void (*glAttachShader)(GlUint, GlUint) = nullptr;
    void (*glLinkProgram)(GlUint) = nullptr;
    void (*glGetProgramiv)(GlUint, GlEnum, GlInt*) = nullptr;
    void (*glGetProgramInfoLog)(GlUint, GlSizei, GlSizei*, GlChar*) = nullptr;
    void (*glUseProgram)(GlUint) = nullptr;

    void (*glDrawArrays)(GlEnum, GlInt, GlSizei) = nullptr;
};

/// EGL eglSwapBuffers interception seam for Android ARM64 (Dobby/ShadowHook) & Linux mcpelauncher (LD_PRELOAD).
class Gles32SwapHook {
public:
    using SwapCallback = std::function<void(EglDisplay, EglSurface, uint32_t width, uint32_t height)>;

    static Gles32SwapHook& Instance() noexcept;

    void BindOriginalSwap(Gles32ProcTable::PFN_eglSwapBuffers origSwap) noexcept;
    void SetSwapCallback(SwapCallback cb) noexcept;
    void NotifyNativeFramebuffer(GlUint colorFbo, GlUint colorTex, GlUint depthTex, uint32_t width, uint32_t height) noexcept;

    [[nodiscard]] GlUint NativeColorFbo() const noexcept { return mNativeColorFbo.load(std::memory_order_acquire); }
    [[nodiscard]] GlUint NativeColorTex() const noexcept { return mNativeColorTex.load(std::memory_order_acquire); }
    [[nodiscard]] GlUint NativeDepthTex() const noexcept { return mNativeDepthTex.load(std::memory_order_acquire); }

    /// Trampoline target called by Dobby/ShadowHook or LD_PRELOAD interposer.
    static EglBoolean OnEglSwapBuffers(EglDisplay display, EglSurface surface) noexcept;

private:
    Gles32SwapHook() = default;

    std::mutex                           mMutex;
    Gles32ProcTable::PFN_eglSwapBuffers  mOrigSwap = nullptr;
    SwapCallback                         mCallback;
    std::atomic<GlUint>                  mNativeColorFbo{ 0u };
    std::atomic<GlUint>                  mNativeColorTex{ 0u };
    std::atomic<GlUint>                  mNativeDepthTex{ 0u };
    std::atomic<uint32_t>                mNativeW{ 0u };
    std::atomic<uint32_t>                mNativeH{ 0u };
};

/// OpenGL ES 3.2 implementation of bedrocklod::rhi::ILodBackend.
class Gles32Backend final : public ILodBackend {
public:
    explicit Gles32Backend(const MobileBudget& budget = MobileBudget{}) noexcept;
    ~Gles32Backend() override;

    Gles32Backend(const Gles32Backend&) = delete;
    Gles32Backend& operator=(const Gles32Backend&) = delete;

    /// Loads dynamic EGL/GLES 3.2 procs, compiles shaders, and allocates SSBO/UBO/clipmap/shadow targets.
    /// Must be called on a thread with a current OpenGL ES 3.2 EGL context.
    bool Initialize(uint32_t initialWidth, uint32_t initialHeight) noexcept;
    void Shutdown() noexcept;

    void SetShaderDirectory(const std::filesystem::path& shaderDir) noexcept;
    void SetVisibleDrawList(const std::vector<GlesDrawSectionItem>& items) noexcept;
    void SetCompositeParams(const GlesCompositeParams& params) noexcept;
    void MarkShadowDirty() noexcept { mShadowDirty.store(true, std::memory_order_release); }

    /// Updates 512^2 heightfield (normalized 0..1 floats) & top-color (RGBA8) clipmaps.
    bool UploadClipmaps(const float* heightNorm, const uint32_t* rgba8Colors, uint32_t dim) noexcept;
    /// Updates 128^2 R32UI per-chunk/per-subchunk native occlusion mask.
    bool UploadNativeChunkMask(const uint32_t* maskWords, uint32_t dim) noexcept;

    void EvictSection(uint64_t sectionHash) noexcept;
    void ClearAllSections() noexcept;

    [[nodiscard]] const MobileBudget& Budget() const noexcept { return mBudget; }
    [[nodiscard]] bool IsInitialized() const noexcept { return mInitialized; }
    [[nodiscard]] uint32_t ActiveQuadCount() const noexcept { return mActiveQuads; }
    [[nodiscard]] uint32_t ResidentSectionCount() const noexcept { return static_cast<uint32_t>(mSlices.size()); }
    [[nodiscard]] uint32_t ArenaUsedBytes() const noexcept { return mUsedArenaBytes; }
    [[nodiscard]] GlUint LodColorTexture() const noexcept { return mLodColorTex; }
    [[nodiscard]] GlUint LodLinearDepthTexture() const noexcept { return mLodLinearDepthTex; }

    // ========================================================================
    // rhi::ILodBackend (5-Method RHI Seam)
    // ========================================================================
    [[nodiscard]] BackendApi Api() const noexcept override { return BackendApi::Gles32; }
    [[nodiscard]] const char* BackendName() const noexcept override { return "OpenGL ES 3.2"; }

    bool UploadQuads(const LodQuadUploadBatch& batch) noexcept override;
    bool RenderShadowPass(const LodPassContext& ctx) noexcept override;
    bool RenderTerrainPass(const LodPassContext& ctx) noexcept override;
    bool CompositeOverNative(const LodCompositeContext& ctx) noexcept override;
    bool Resize(uint32_t width, uint32_t height) noexcept override;

    static bool LoadProcTable(Gles32ProcTable& outTable) noexcept;

private:
    struct GpuSlice {
        uint64_t sectionHash   = 0ull;
        uint32_t byteOffset    = 0u;
        uint32_t byteSize      = 0u;
        uint32_t quadOffset    = 0u;
        uint32_t quadCount     = 0u;
        uint8_t  detailLevel   = 0u;
        uint64_t lastUsedFrame = 0ull;
    };

    struct FreeBlock {
        uint32_t offset = 0u;
        uint32_t size   = 0u;
    };

    bool CompileAllPrograms() noexcept;
    GlUint CompileStage(GlEnum stageType, const char* filename, const char* embeddedFallback) noexcept;
    GlUint LinkProgram(GlUint vs, GlUint fs, const char* debugName) noexcept;
    std::string LoadShaderText(const char* filename, const char* embeddedFallback) const;

    bool AllocateQuadArena() noexcept;
    bool AllocateClipmapsAndShadow() noexcept;
    bool AllocateRenderTargets(uint32_t width, uint32_t height) noexcept;
    void DestroyRenderTargets() noexcept;

    bool AllocArenaBytesLocked(uint32_t bytes, uint32_t& outOffset) noexcept;
    void FreeArenaBytesLocked(uint32_t offset, uint32_t size) noexcept;
    bool EvictOldestSliceLocked(uint64_t protectHash) noexcept;

    bool UploadFrameUniforms(const LodPassContext& ctx) noexcept;

    MobileBudget              mBudget{};
    Gles32ProcTable           mGl{};
    std::filesystem::path     mShaderDir;
    mutable std::mutex        mMutex;

    bool                      mInitialized    = false;
    uint32_t                  mOutW           = 0u;
    uint32_t                  mOutH           = 0u;
    uint64_t                  mFrameCounter   = 0ull;
    uint64_t                  mLastShadowFrame = 0ull;
    std::atomic<bool>         mShadowDirty{ true };

    // GPU Objects
    GlUint mEmptyVao          = 0u;
    GlUint mQuadSsbo          = 0u;
    GlUint mFrameUbo          = 0u;
    GlUint mSectionUbo        = 0u;
    GlUint mCompositeUbo      = 0u;

    GlUint mTerrainProgram    = 0u;
    GlUint mShadowProgram     = 0u;
    GlUint mCompositeProgram  = 0u;

    // Offscreen terrain targets
    GlUint mTerrainFbo        = 0u;
    GlUint mLodColorTex       = 0u; // GL_RGBA16F
    GlUint mLodLinearDepthTex = 0u; // GL_R32F
    GlUint mLodDepthRb        = 0u; // GL_DEPTH_COMPONENT24

    // Optional Tier-1 1024^2 D16 shadow map
    GlUint mShadowFbo         = 0u;
    GlUint mShadowTex         = 0u; // GL_DEPTH_COMPONENT16

    // 512^2 Tier-2 clipmaps + 128^2 native chunk mask
    GlUint mHeightClipTex     = 0u; // GL_R16F
    GlUint mColorClipTex      = 0u; // GL_RGBA8
    GlUint mNativeMaskTex     = 0u; // GL_R32UI

    // Quad SSBO suballocator (32..48 MB MobileBudget)
    uint32_t                                 mUsedArenaBytes = 0u;
    uint32_t                                 mActiveQuads    = 0u;
    std::vector<FreeBlock>                   mFreeBlocks;
    std::unordered_map<uint64_t, GpuSlice>   mSlices;

    std::vector<GlesDrawSectionItem>         mVisibleDrawList;
    GlesCompositeParams                      mCompositeParams{};
};

} // namespace bedrocklod::rhi
