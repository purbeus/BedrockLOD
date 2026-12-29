#include "bedrock/WorldHook.h"
#include "d3d12/StandaloneD3D12Hook.h"
#include "interop/BedrockHostApiV1.h"
#include "core/LogDir.h"
#include "core/Logger.h"
#include "lod/LodManager.h"
#include "render/HorizonRenderer.h"

#include <MinHook.h>
#include <Windows.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

namespace bedrocklod::bedrock {
namespace {

struct HookRec { void* target; void* detour; };
std::vector<HookRec> g_Hooks;
BedrockStructOffsets g_St{};

using FnPreRenderUpdate = void(__fastcall*)(void* self, void* screenCtx, void* params);
using FnRenderCamera    = void(__fastcall*)(void* self, void* actorCtx, const void* renderObj, void* ci);
using FnChunkBuild      = void(__fastcall*)(void* self, void* renderChunkGeom, bool a3, int a4, bool a5, const void* a6);
using FnBlockChanged    = void(__fastcall*)(void* self, void* src, const int32_t* pos, uint32_t layer, const void* blk, const void* oldBlk, int flags, const void* syncMsg, int evtTarget, void* changeSrc);

FnPreRenderUpdate g_OrigPreRender = nullptr;
FnRenderCamera    g_OrigRender    = nullptr;
FnChunkBuild      g_OrigChunkBld  = nullptr;
FnBlockChanged    g_OrigBlkChg    = nullptr;

std::atomic<float>    g_SmoothedNativeChunks{ 16.0f };
std::atomic<int32_t>  g_CamChunkX{ 0 }, g_CamChunkZ{ 0 };
std::atomic<int32_t>  g_LastDimId{ -1 };
std::atomic<uint32_t> g_FrameIdx{ 0u };
std::atomic<bool>     g_WorldActive{ false };
std::atomic<uint32_t> g_PresentsSinceCam{ 0u };
std::atomic<uint32_t> g_CamFailCount{ 0u };
std::atomic<bool>     g_WarnedCamDiag{ false };

struct CamExtract {
    float view[16]{};
    float proj[16]{};
    float pos[3]{};
    float nearP         = 0.05f;
    float farP          = 512.0f;
    float fov           = 1.22173048f;
    float aspect        = 16.0f / 9.0f;
    bool  depthInverted = false;
};

struct CamDiag {
    int         reason = 0;
    const void* wsCam  = nullptr;
    uint64_t    viewQ[5]{};
    uint64_t    projQ[5]{};
    float       p0 = 0.0f, p5 = 0.0f, p10 = 0.0f, p11 = 0.0f, p14 = 0.0f, p15 = 0.0f;
};

inline bool IsFinite3(const float* p) noexcept {
    return std::isfinite(p[0]) && std::isfinite(p[1]) && std::isfinite(p[2]);
}

// Verbatim verified 1.26.7101.0 MatrixStack::stack (MSVC _MD std::deque<Matrix>, _DEQUESIZ==1) extractor
bool TryReadMatrixStackTop(const uint8_t* stackBase, float out16[16]) noexcept {
    if (stackBase == nullptr) return false;
    __try {
        core::BeginSehProbe();
        const auto* const* map     = *reinterpret_cast<const uint8_t* const* const*>(stackBase + 8u);
        const size_t       mapSize = *reinterpret_cast<const size_t*>(stackBase + 16u);
        const size_t       myOff   = *reinterpret_cast<const size_t*>(stackBase + 24u);
        const size_t       mySize  = *reinterpret_cast<const size_t*>(stackBase + 32u);
        bool ok = false;
        if (map != nullptr && mapSize > 0u && mySize > 0u && mySize <= 4096u) {
            const size_t idx = (myOff + mySize - 1u) % mapSize;
            const uint8_t* topPtr = map[idx];
            if (topPtr != nullptr) {
                std::memcpy(out16, topPtr, 64u);
                ok = true;
            }
        }
        core::EndSehProbe();
        return ok;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        core::EndSehProbe();
        return false;
    }
}

bool TryExtractCamera(
    const void*                 fallbackPosPtr,
    const void*                 mceCam,
    const BedrockStructOffsets& st,
    CamExtract&                 out,
    CamDiag*                    diag = nullptr
) noexcept {
    if (diag != nullptr) { *diag = {}; diag->wsCam = mceCam; }
    if (mceCam == nullptr) { if (diag) diag->reason = 1; return false; }
    __try {
        core::BeginSehProbe();
        const auto* cam = static_cast<const uint8_t*>(mceCam);
        if (diag != nullptr) {
            std::memcpy(diag->viewQ, cam + st.camViewMatrixStack, 40u);
            std::memcpy(diag->projQ, cam + st.camProjMatrixStack, 40u);
        }
        if (!TryReadMatrixStackTop(cam + st.camViewMatrixStack, out.view)) {
            if (diag) diag->reason = 2;
            core::EndSehProbe();
            return false;
        }
        if (!TryReadMatrixStackTop(cam + st.camProjMatrixStack, out.proj)) {
            if (diag) diag->reason = 3;
            core::EndSehProbe();
            return false;
        }
        if (diag != nullptr) {
            diag->p0 = out.proj[0]; diag->p5 = out.proj[5]; diag->p10 = out.proj[10];
            diag->p11 = out.proj[11]; diag->p14 = out.proj[14]; diag->p15 = out.proj[15];
        }
        if (std::fabs(out.proj[15]) > 1e-4f || std::fabs(out.proj[11]) < 0.5f ||
            std::fabs(out.proj[0]) < 1e-4f || std::fabs(out.proj[5]) < 1e-4f) {
            if (diag) diag->reason = 4;
            core::EndSehProbe();
            return false;
        }

        // Remap OpenGL [-1, 1] NDC-Z -> D3D12 [0, 1] NDC-Z (exact match to VibrantPT StandaloneWorldAdapter)
        out.proj[2]  = 0.5f * out.proj[2]  + 0.5f * out.proj[3];
        out.proj[6]  = 0.5f * out.proj[6]  + 0.5f * out.proj[7];
        out.proj[10] = 0.5f * out.proj[10] + 0.5f * out.proj[11];
        out.proj[14] = 0.5f * out.proj[14] + 0.5f * out.proj[15];

        const bool hasViewTrans =
            (std::fabs(out.view[12]) > 1e-4f || std::fabs(out.view[13]) > 1e-4f || std::fabs(out.view[14]) > 1e-4f);
        if (hasViewTrans) {
            out.pos[0] = -(out.view[0] * out.view[12] + out.view[1] * out.view[13] + out.view[2] * out.view[14]);
            out.pos[1] = -(out.view[4] * out.view[12] + out.view[5] * out.view[13] + out.view[6] * out.view[14]);
            out.pos[2] = -(out.view[8] * out.view[12] + out.view[9] * out.view[13] + out.view[10] * out.view[14]);
            if (!IsFinite3(out.pos)) {
                if (diag) diag->reason = 5;
                core::EndSehProbe();
                return false;
            }
        } else {
            const auto* cpos = reinterpret_cast<const float*>(cam + st.camPosition);
            const auto* fpos = static_cast<const float*>(fallbackPosPtr);
            if (IsFinite3(cpos) && (cpos[0] * cpos[0] + cpos[1] * cpos[1] + cpos[2] * cpos[2]) > 1e-4f) {
                std::memcpy(out.pos, cpos, 12u);
            } else if (fpos != nullptr && IsFinite3(fpos) && (fpos[0] * fpos[0] + fpos[1] * fpos[1] + fpos[2] * fpos[2]) > 1e-4f) {
                std::memcpy(out.pos, fpos, 12u);
            } else {
                if (diag) diag->reason = 6;
                core::EndSehProbe();
                return false;
            }
            out.view[12] = -(out.pos[0] * out.view[0] + out.pos[1] * out.view[4] + out.pos[2] * out.view[8]);
            out.view[13] = -(out.pos[0] * out.view[1] + out.pos[1] * out.view[5] + out.pos[2] * out.view[9]);
            out.view[14] = -(out.pos[0] * out.view[2] + out.pos[1] * out.view[6] + out.pos[2] * out.view[10]);
        }

        out.aspect = *reinterpret_cast<const float*>(cam + st.camAspectRatio);
        out.fov    = *reinterpret_cast<const float*>(cam + st.camFov);
        out.nearP  = *reinterpret_cast<const float*>(cam + st.camZNear);
        out.farP   = *reinterpret_cast<const float*>(cam + st.camZFar);
        if (out.fov > 3.2f) out.fov *= 0.0174532925f;

        if (!std::isfinite(out.fov) || out.fov <= 0.15f || out.fov >= 3.1f) {
            const float df = 2.0f * std::atan(1.0f / std::max(std::fabs(out.proj[5]), 1e-4f));
            out.fov = (std::isfinite(df) && df > 0.15f && df < 3.1f) ? df : 1.22173048f;
        }
        if (!std::isfinite(out.aspect) || out.aspect <= 0.1f || out.aspect > 10.0f) {
            const float da = std::fabs(out.proj[5] / out.proj[0]);
            out.aspect = (std::isfinite(da) && da > 0.1f && da < 10.0f) ? da : (16.0f / 9.0f);
        }
        out.depthInverted = (out.proj[14] > 0.0f);
        if (!std::isfinite(out.nearP) || !std::isfinite(out.farP) || out.nearP <= 0.001f || out.farP <= out.nearP) {
            float n = 0.05f, f = 512.0f;
            if (std::fabs(out.proj[10]) > 1e-6f && std::fabs(out.proj[10] + 1.0f) > 1e-6f) {
                const float cn = out.depthInverted ? (out.proj[14] / (out.proj[10] + 1.0f)) : (out.proj[14] / out.proj[10]);
                const float cf = out.depthInverted ? (out.proj[14] / out.proj[10]) : (out.proj[14] / (out.proj[10] + 1.0f));
                if (std::isfinite(cn) && std::isfinite(cf) && cn > 0.001f && cf > cn) { n = cn; f = cf; }
            }
            out.nearP = n;
            out.farP  = f;
        }
        core::EndSehProbe();
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        if (diag) diag->reason = 9;
        core::EndSehProbe();
        return false;
    }
}

bool TryReadEnvironment(
    const void*                 lrcSelf,
    const BedrockStructOffsets& st,
    int32_t&                    outDimId,
    float&                      outRain,
    float&                      outThunder,
    float&                      outTimeOfDay
) noexcept {
    outDimId     = 0;
    outRain      = 0.0f;
    outThunder   = 0.0f;
    outTimeOfDay = 0.25f;
    if (lrcSelf == nullptr) return false;
    __try {
        core::BeginSehProbe();
        const auto* dim = *reinterpret_cast<const uint8_t* const*>(static_cast<const uint8_t*>(lrcSelf) + st.lrcDimension);
        if (dim != nullptr) {
            // Verified 1.26.7101.0 Dimension::vtbl[3]: void(__fastcall*)(const void* dim, int* outDimId)
            using FnGetDimId = void(__fastcall*)(const void* dim, int* outDimId);
            void* const* dimVtbl = *reinterpret_cast<void* const* const*>(dim);
            if (dimVtbl != nullptr && dimVtbl[st.dimGetDimIdVidx] != nullptr) {
                int dimTmp = 0;
                reinterpret_cast<FnGetDimId>(dimVtbl[st.dimGetDimIdVidx])(dim, &dimTmp);
                if (dimTmp >= 0 && dimTmp <= 2) outDimId = dimTmp;
            }
            // Capture full-world Dimension::mChunkSource for standalone fallback (never use RenderChunkBuilder::mLocalSource!)
            void* dimCs = *reinterpret_cast<void* const*>(dim + st.dimChunkSource);
            if (dimCs != nullptr) {
                lod::LodManager::Instance().SetActiveDimChunkSource(dimCs);
            }
            // Verified 1.26.7101.0 Dimension::mLevel (+192) & ILevel::vtbl[133]: int64_t(__fastcall*)(const void* level)
            const auto* level = *reinterpret_cast<const uint8_t* const*>(dim + st.dimLevel);
            if (level != nullptr) {
                static const BedrockHostApiV1* sHostApi = nullptr;
                static bool sHostQueried = false;
                if (!sHostQueried) {
                    sHostQueried = true;
                    if (HMODULE hHost = ::GetModuleHandleW(L"BedrockInjector.dll")) {
                        if (auto fn = reinterpret_cast<PFN_BedrockInjector_QueryHostApiV1>(::GetProcAddress(hHost, "BedrockInjector_QueryHostApiV1"))) {
                            sHostApi = fn(BEDROCK_HOST_API_ABI_V1);
                        }
                    }
                }
                if (sHostApi != nullptr && sHostApi->NotifyActiveDimension != nullptr) {
                    static const void* sLastDim = nullptr;
                    static const void* sLastLvl = nullptr;
                    static int32_t     sLastDid = -999;
                    const bool hostInactive = (sHostApi->IsWorldActive != nullptr && sHostApi->IsWorldActive() == 0);
                    if (dim != sLastDim || level != sLastLvl || outDimId != sLastDid || hostInactive) {
                        sLastDim = dim; sLastLvl = level; sLastDid = outDimId;
                        sHostApi->NotifyActiveDimension(
                            const_cast<void*>(static_cast<const void*>(dim)),
                            const_cast<void*>(static_cast<const void*>(level)),
                            outDimId
                        );
                    }
                }
                using FnGetTime = int64_t(__fastcall*)(const void* level);
                void* const* lvlVtbl = *reinterpret_cast<void* const* const*>(level);
                if (lvlVtbl != nullptr && lvlVtbl[st.levelGetTimeVidx] != nullptr) {
                    const int64_t ticks = reinterpret_cast<FnGetTime>(lvlVtbl[st.levelGetTimeVidx])(level);
                    const int64_t dayTick = (((ticks - 6000ll) % 24000ll) + 24000ll) % 24000ll;
                    outTimeOfDay = static_cast<float>(dayTick) / 24000.0f;
                }
            }
            const auto* weather = *reinterpret_cast<const uint8_t* const*>(dim + st.dimWeather);
            if (weather != nullptr) {
                const float r = *reinterpret_cast<const float*>(weather + st.weatherRainLevel);
                const float l = *reinterpret_cast<const float*>(weather + st.weatherLightning);
                if (std::isfinite(r)) outRain    = std::clamp(r, 0.0f, 1.0f);
                if (std::isfinite(l)) outThunder = std::clamp(l, 0.0f, 1.0f);
            }
        }
        core::EndSehProbe();
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        core::EndSehProbe();
        return false;
    }
}

bool TryReadViewRenderDataSafe(const void* renderObj, const BedrockStructOffsets& st, bool& outShadow, float outPos[3]) noexcept {
    outShadow = false;
    if (renderObj == nullptr) return false;
    __try {
        core::BeginSehProbe();
        const auto* vd = static_cast<const uint8_t*>(renderObj);
        outShadow = (*reinterpret_cast<const uint8_t*>(vd + st.vrdIsShadowPass)) != 0u;
        std::memcpy(outPos, vd + st.vrdCameraPos, 12u);
        const bool ok = IsFinite3(outPos);
        core::EndSehProbe();
        return ok;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        core::EndSehProbe();
        return false;
    }
}

void ExtractAndPublishCamera(const char* srcTag, void* lrc, const void* fallbackPosPtr) noexcept {
    if (lrc == nullptr) return;
    const auto* base = static_cast<const uint8_t*>(lrc);
    const void* mceCam = base + g_St.lrcWorldSpaceCamera;

    CamExtract ce{};
    CamDiag diag{};
    const bool logFail = !g_WarnedCamDiag.load(std::memory_order_relaxed);
    if (!TryExtractCamera(fallbackPosPtr, mceCam, g_St, ce, logFail ? &diag : nullptr)) {
        if (logFail && g_CamFailCount.fetch_add(1u, std::memory_order_relaxed) == 4u) {
            if (!g_WarnedCamDiag.exchange(true, std::memory_order_acq_rel)) {
                core::LogFormat("WARN", "[StandaloneCamDiag] (%s) reason=%d wsCam=%p viewQ=[%llx,%llx,%llx,%llx,%llx] projQ=[%llx,%llx,%llx,%llx,%llx] p=[%.3f,%.3f,%.4f,%.1f,%.4f,%.1f]",
                                srcTag, diag.reason, diag.wsCam,
                                static_cast<unsigned long long>(diag.viewQ[0]), static_cast<unsigned long long>(diag.viewQ[1]),
                                static_cast<unsigned long long>(diag.viewQ[2]), static_cast<unsigned long long>(diag.viewQ[3]),
                                static_cast<unsigned long long>(diag.viewQ[4]),
                                static_cast<unsigned long long>(diag.projQ[0]), static_cast<unsigned long long>(diag.projQ[1]),
                                static_cast<unsigned long long>(diag.projQ[2]), static_cast<unsigned long long>(diag.projQ[3]),
                                static_cast<unsigned long long>(diag.projQ[4]),
                                diag.p0, diag.p5, diag.p10, diag.p11, diag.p14, diag.p15);
            }
        }
        return;
    }

    int32_t dimId = 0;
    float rainLvl = 0.0f, thunderLvl = 0.0f, timeNorm = 0.25f;
    TryReadEnvironment(lrc, g_St, dimId, rainLvl, thunderLvl, timeNorm);

    g_PresentsSinceCam.store(0u, std::memory_order_relaxed);
    g_WorldActive.store(true, std::memory_order_release);
    g_CamChunkX.store(static_cast<int32_t>(std::floor(ce.pos[0])) >> 4, std::memory_order_relaxed);
    g_CamChunkZ.store(static_cast<int32_t>(std::floor(ce.pos[2])) >> 4, std::memory_order_relaxed);

    static std::atomic<bool> sLoggedFirstCam{ false };
    if (!sLoggedFirstCam.exchange(true, std::memory_order_acq_rel)) {
        core::LogFormat("INFO", "[StandaloneCam] first camera locked (%s) pos=(%.1f,%.1f,%.1f) fov=%.3f aspect=%.3f near=%.4f far=%.1f invZ=%d dim=%d tod=%.3f",
                        srcTag, ce.pos[0], ce.pos[1], ce.pos[2], ce.fov, ce.aspect, ce.nearP, ce.farP,
                        ce.depthInverted ? 1 : 0, dimId, timeNorm);
    }

    const int32_t prevDim = g_LastDimId.exchange(dimId, std::memory_order_acq_rel);
    if (prevDim != -1 && prevDim != dimId) {
        render::HorizonRenderer::Instance().OnWorldReset(dimId);
    }

    // Physical Overworld sun/sky curve matching VibrantPT StandaloneWorldAdapter (scaled by standaloneExposure in shader)
    constexpr float kPi = 3.14159265359f;
    const float celAngle = timeNorm * 2.0f * kPi;
    const float sx = -std::sin(celAngle);
    const float sy =  std::cos(celAngle);
    auto lerpf = [](float a, float b, float t) noexcept { return a + (b - a) * t; };
    auto smoothf = [](float e0, float e1, float x) noexcept {
        const float u = std::clamp((x - e0) / (e1 - e0), 0.0f, 1.0f);
        return u * u * (3.0f - 2.0f * u);
    };

    const float dayT = smoothf(-0.04f, 0.32f, sy);
    const float twiT = smoothf(-0.18f, 0.02f, sy) * (1.0f - smoothf(0.02f, 0.26f, sy));
    constexpr float kNightZen[3]{ 0.008f, 0.016f, 0.042f };
    constexpr float kNightHor[3]{ 0.018f, 0.032f, 0.068f };
    constexpr float kTwiZen[3]  { 0.055f, 0.045f, 0.320f };
    constexpr float kTwiHor[3]  { 1.320f, 0.480f, 0.190f };
    constexpr float kDayZen[3]  { 0.060f, 0.240f, 0.720f };
    constexpr float kDayHor[3]  { 0.420f, 0.660f, 0.980f };

    float skyZen[3]{}, skyHor[3]{}, sunRad[3]{};
    for (int i = 0; i < 3; ++i) {
        skyZen[i] = lerpf(lerpf(kNightZen[i], kDayZen[i], dayT), kTwiZen[i], twiT);
        skyHor[i] = lerpf(lerpf(kNightHor[i], kDayHor[i], dayT), kTwiHor[i], twiT);
    }

    float sunDir[3]{ sx, sy, 0.16f };
    if (sy >= -0.06f) {
        const float sunT = smoothf(-0.06f, 0.28f, sy);
        const float riseFade = smoothf(-0.06f, 0.10f, sy);
        sunRad[0] = lerpf(3.8f, 3.6f, sunT) * riseFade;
        sunRad[1] = lerpf(1.9f, 3.2f, sunT) * riseFade;
        sunRad[2] = lerpf(0.85f, 2.6f, sunT) * riseFade;
    } else {
        sunDir[0] = -sx; sunDir[1] = -sy; sunDir[2] = -0.16f;
        const float moonFade = smoothf(-0.06f, -0.20f, sy);
        sunRad[0] = 0.10f * moonFade;
        sunRad[1] = 0.13f * moonFade;
        sunRad[2] = 0.22f * moonFade;
    }

    const float rainAtten = lerpf(1.0f, 0.35f, rainLvl);
    const float skyDark   = lerpf(1.0f, 0.58f, rainLvl);
    for (int i = 0; i < 3; ++i) {
        sunRad[i] *= rainAtten;
        skyZen[i] *= skyDark;
        skyHor[i] *= skyDark;
    }

    BedrockLodFrameInputV1 in{};
    in.structSize = sizeof(BedrockLodFrameInputV1);
    in.abiVersion = BEDROCK_MOD_INTEROP_ABI_V2;
    std::memcpy(in.viewMatrix, ce.view, sizeof(ce.view));
    std::memcpy(in.projMatrixUnjittered, ce.proj, sizeof(ce.proj));
    std::memcpy(in.cameraPos, ce.pos, sizeof(ce.pos));
    in.nearPlane       = std::clamp(ce.nearP, 0.025f, 4.0f);
    in.farPlane        = std::clamp(ce.farP, 96.0f, 2048.0f);
    in.fovRadians      = std::clamp(ce.fov, 0.35f, 2.2f);
    in.aspectRatio     = std::clamp(ce.aspect, 0.3f, 4.0f);
    in.depthInverted   = ce.depthInverted ? 1u : 0u;
    in.dimensionId     = dimId;
    in.sunDir[0]       = sunDir[0];
    in.sunDir[1]       = (std::fabs(sunDir[1]) > 0.05f) ? std::fabs(sunDir[1]) : 0.12f;
    in.sunDir[2]       = sunDir[2];
    in.sunElevationSin = sy;
    std::memcpy(in.sunRadiance, sunRad, sizeof(sunRad));
    std::memcpy(in.skyZenith,   skyZen, sizeof(skyZen));
    std::memcpy(in.skyHorizon,  skyHor, sizeof(skyHor));
    std::memcpy(in.fogColor,    skyHor, sizeof(skyHor));
    in.timeOfDayNorm   = timeNorm;
    in.rainLevel       = rainLvl;
    in.thunderLevel    = thunderLvl;
    in.detectedNativeRenderDistBlocks = std::clamp(g_SmoothedNativeChunks.load(std::memory_order_relaxed) * 16.0f, 96.0f, in.farPlane);
    in.frameIndex      = g_FrameIdx.fetch_add(1u, std::memory_order_relaxed);
    in.preExposure     = 0.25f;
    in.lodRadianceScale    = 0.25f;
    in.nightRadianceScale  = 0.25f;
    in.waterReflExposure   = 0.25f;
    in.cloudAltitudeBlocks = 192.0f;
    render::HorizonRenderer::Instance().UpdateFrameInput(in);
}

void __fastcall DetourPreRender(void* self, void* sc, void* params) {
    g_OrigPreRender(self, sc, params);
    if (self == nullptr) return;
    const auto* base = static_cast<const uint8_t*>(self);
    ExtractAndPublishCamera("preRenderUpdate", self, base + g_St.lrcCameraPos);
}

void __fastcall DetourRender(void* self, void* actorCtx, const void* renderObj, void* ci) {
    if (self != nullptr) {
        bool isShadow = false;
        float vdPos[3]{};
        const bool vdOk = TryReadViewRenderDataSafe(renderObj, g_St, isShadow, vdPos);
        if (!vdOk || !isShadow) {
            const void* fb = vdOk ? static_cast<const void*>(vdPos)
                                  : static_cast<const void*>(static_cast<const uint8_t*>(self) + g_St.lrcCameraPos);
            ExtractAndPublishCamera("$render", self, fb);
        }
    }
    g_OrigRender(self, actorCtx, renderObj, ci);
}

void __fastcall DetourChunkBuild(void* self, void* rcg, bool a3, int a4, bool a5, const void* a6) {
    g_OrigChunkBld(self, rcg, a3, a4, a5, a6);
    if (!core::IsReadableUserMemory(rcg, g_St.rcgPosition + 12u)) return;
    __try {
        core::BeginSehProbe();
        const auto* pos = reinterpret_cast<const int32_t*>(static_cast<const uint8_t*>(rcg) + g_St.rcgPosition);
        const int32_t cx = pos[0] >> 4;
        const int32_t cy = pos[1] >> 4;
        const int32_t cz = pos[2] >> 4;
        const int32_t dx = std::abs(cx - g_CamChunkX.load(std::memory_order_relaxed));
        const int32_t dz = std::abs(cz - g_CamChunkZ.load(std::memory_order_relaxed));
        const float obs = static_cast<float>(std::max(dx, dz) + 1);
        if (obs >= 5.0f && obs <= 72.0f) {
            float prev = g_SmoothedNativeChunks.load(std::memory_order_relaxed);
            float next = (obs > prev) ? (prev * 0.85f + obs * 0.15f) : (prev * 0.995f + obs * 0.005f);
            g_SmoothedNativeChunks.store(next, std::memory_order_relaxed);
        }
        // Do NOT pass RenderChunkBuilder::mLocalSource (tiny 3x3 worker window); Dimension::mChunkSource is authoritative!
        lod::LodManager::Instance().NotifyLiveChunkBuilt(cx, cy, cz, nullptr);
        core::EndSehProbe();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        core::EndSehProbe();
    }
}

void __fastcall DetourBlockChanged(
    void* self, void* src, const int32_t* pos, uint32_t layer,
    const void* blk, const void* oldBlk, int flags, const void* syncMsg, int evtTarget, void* changeSrc
) {
    g_OrigBlkChg(self, src, pos, layer, blk, oldBlk, flags, syncMsg, evtTarget, changeSrc);
    if (!core::IsReadableUserMemory(pos, 12u, 3u)) return;
    __try {
        core::BeginSehProbe();
        lod::LodManager::Instance().NotifyLiveBlockChanged(pos[0], pos[1], pos[2]);
        core::EndSehProbe();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        core::EndSehProbe();
    }
}

bool AddDetour(uintptr_t va, void* detour, void** orig, const char* name) {
    if (va == 0u) return false;
    void* target = reinterpret_cast<void*>(va);
    if (MH_CreateHook(target, detour, orig) != MH_OK && MH_CreateHook(target, detour, orig) != MH_ERROR_ALREADY_CREATED) return false;
    if (MH_EnableHook(target) != MH_OK && MH_EnableHook(target) != MH_ERROR_ENABLED) return false;
    g_Hooks.push_back(HookRec{ target, detour });
    core::LogFormat("INFO", "[WorldHook] Hooked %s @ 0x%llX", name, static_cast<unsigned long long>(va));
    return true;
}

} // namespace

WorldHook& WorldHook::Instance() noexcept {
    static WorldHook* sInst = new WorldHook();
    return *sInst;
}

bool WorldHook::Install(const BedrockOffsets& offsets) noexcept {
    if (mInstalled.exchange(true, std::memory_order_acq_rel)) return true;
    if (!offsets.IsVerified()) {
        core::LogWarn("[WorldHook] Offsets not verified for host PE; standalone camera hooks skipped safely.");
        mInstalled.store(false, std::memory_order_release);
        return false;
    }
    g_St = offsets.Structs();
    MH_Initialize();

    AddDetour(offsets.ResolveVA("LevelRendererCamera::$preRenderUpdate"), reinterpret_cast<void*>(&DetourPreRender), reinterpret_cast<void**>(&g_OrigPreRender), "LevelRendererCamera::$preRenderUpdate");
    AddDetour(offsets.ResolveVA("LevelRendererCamera::$render"), reinterpret_cast<void*>(&DetourRender), reinterpret_cast<void**>(&g_OrigRender), "LevelRendererCamera::$render");
    AddDetour(offsets.ResolveVA("RenderChunkBuilder::build"), reinterpret_cast<void*>(&DetourChunkBuild), reinterpret_cast<void**>(&g_OrigChunkBld), "RenderChunkBuilder::build");
    AddDetour(offsets.ResolveVA("Dimension::$onBlockChanged"), reinterpret_cast<void*>(&DetourBlockChanged), reinterpret_cast<void**>(&g_OrigBlkChg), "Dimension::$onBlockChanged");
    return !g_Hooks.empty();
}

void WorldHook::OnPresentTick() noexcept {
    if (!mInstalled.load(std::memory_order_acquire)) return;
    if (!g_WorldActive.load(std::memory_order_acquire)) return;
    const uint32_t idle = g_PresentsSinceCam.fetch_add(1u, std::memory_order_relaxed) + 1u;
    if (idle > 20u && g_WorldActive.exchange(false, std::memory_order_acq_rel)) {
        g_LastDimId.store(-1, std::memory_order_release);
        if (HMODULE hHost = ::GetModuleHandleW(L"BedrockInjector.dll")) {
            if (auto fn = reinterpret_cast<PFN_BedrockInjector_QueryHostApiV1>(::GetProcAddress(hHost, "BedrockInjector_QueryHostApiV1"))) {
                if (const BedrockHostApiV1* hostApi = fn(BEDROCK_HOST_API_ABI_V1); hostApi && hostApi->NotifyWorldReset) {
                    hostApi->NotifyWorldReset(-1);
                }
            }
        }
        core::LogInfo("[StandaloneCam] Menu/idle detected (>20 Presents without camera); resetting world cache.");
        d3d12::StandaloneD3D12Hook::Instance().ResetTargets();
        render::HorizonRenderer::Instance().OnWorldReset(-1);
    }
}

void WorldHook::Uninstall() noexcept {
    if (!mInstalled.exchange(false, std::memory_order_acq_rel)) return;
    if (core::IsProcessTerminating()) return;
    for (auto it = g_Hooks.rbegin(); it != g_Hooks.rend(); ++it) {
        MH_DisableHook(it->target);
        MH_RemoveHook(it->target);
    }
    g_Hooks.clear();
}

} // namespace bedrocklod::bedrock
