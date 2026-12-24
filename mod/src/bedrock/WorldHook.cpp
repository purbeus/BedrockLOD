#include "bedrock/WorldHook.h"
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

std::atomic<float>   g_SmoothedNativeChunks{ 16.0f };
std::atomic<int32_t> g_CamChunkX{ 0 }, g_CamChunkZ{ 0 };
std::atomic<int32_t> g_LastDimId{ -1 };
std::atomic<uint32_t> g_FrameIdx{ 0u };

bool TryReadMatrixStackTop(const uint8_t* stackBase, float out16[16]) noexcept {
    if (!core::IsReadableUserMemory(stackBase, 40u)) return false;
    __try {
        ++g_BedrockLodSehProbeDepth;
        const auto* const* map     = *reinterpret_cast<const uint8_t* const* const*>(stackBase + 8u);
        const size_t       mapSize = *reinterpret_cast<const size_t*>(stackBase + 16u);
        const size_t       myOff   = *reinterpret_cast<const size_t*>(stackBase + 24u);
        const size_t       mySize  = *reinterpret_cast<const size_t*>(stackBase + 32u);
        bool ok = false;
        if (map != nullptr && mapSize > 0u && mySize > 0u && mySize <= 4096u) {
            const uint8_t* topPtr = map[(myOff + mySize - 1u) % mapSize];
            if (topPtr != nullptr) {
                std::memcpy(out16, topPtr, 64u);
                ok = true;
            }
        }
        --g_BedrockLodSehProbeDepth;
        return ok;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        --g_BedrockLodSehProbeDepth;
        return false;
    }
}

void ExtractAndPublishCamera(void* lrc) noexcept {
    if (!core::IsReadableUserMemory(lrc, 2500u)) return;
    const auto* base = static_cast<const uint8_t*>(lrc);
    const uint8_t* mceCam = base + g_St.lrcWorldSpaceCamera;

    float view[16]{}, proj[16]{};
    if (!TryReadMatrixStackTop(mceCam + g_St.camViewMatrixStack, view)) return;
    if (!TryReadMatrixStackTop(mceCam + g_St.camProjMatrixStack, proj)) return;

    // Validate perspective projection (matches VibrantPT StandaloneWorldAdapter)
    if (std::fabs(proj[15]) > 1e-4f || std::fabs(proj[11]) < 0.5f ||
        std::fabs(proj[0]) < 1e-4f || std::fabs(proj[5]) < 1e-4f) {
        return;
    }

    // Remap OpenGL [-1, 1] NDC-Z -> D3D12 [0, 1] NDC-Z (exact match to VibrantPT w38)
    proj[2]  = 0.5f * proj[2]  + 0.5f * proj[3];
    proj[6]  = 0.5f * proj[6]  + 0.5f * proj[7];
    proj[10] = 0.5f * proj[10] + 0.5f * proj[11];
    proj[14] = 0.5f * proj[14] + 0.5f * proj[15];

    float pos[3]{};
    float aspect = 16.0f / 9.0f, fov = 1.22173f, zNear = 0.05f, zFar = 256.0f;
    int32_t dimId = 0;
    float timeNorm = 0.25f;
    float rainLvl  = 0.0f;
    bool depthInverted = (proj[14] > 0.0f);

    __try {
        ++g_BedrockLodSehProbeDepth;
        const bool hasViewTrans = (std::fabs(view[12]) > 1e-4f || std::fabs(view[13]) > 1e-4f || std::fabs(view[14]) > 1e-4f);
        if (hasViewTrans) {
            pos[0] = -(view[0] * view[12] + view[1] * view[13] + view[2] * view[14]);
            pos[1] = -(view[4] * view[12] + view[5] * view[13] + view[6] * view[14]);
            pos[2] = -(view[8] * view[12] + view[9] * view[13] + view[10] * view[14]);
        } else {
            std::memcpy(pos, mceCam + g_St.camPosition, 12u);
            if (!std::isfinite(pos[0]) || (pos[0] * pos[0] + pos[1] * pos[1] + pos[2] * pos[2]) < 1e-4f) {
                std::memcpy(pos, base + g_St.lrcCameraPos, 12u);
            }
        }

        aspect = *reinterpret_cast<const float*>(mceCam + g_St.camAspectRatio);
        fov    = *reinterpret_cast<const float*>(mceCam + g_St.camFov);
        zNear  = *reinterpret_cast<const float*>(mceCam + g_St.camZNear);
        zFar   = *reinterpret_cast<const float*>(mceCam + g_St.camZFar);

        if (fov > 3.2f) fov *= 0.0174532925f;
        // mWorldSpaceCamera often leaves scalar mFov/mAspectRatio/mZNear/mZFar zeroed -> derive directly from proj!
        if (!std::isfinite(fov) || fov <= 0.15f || fov >= 3.1f) {
            const float df = 2.0f * std::atan(1.0f / std::max(std::fabs(proj[5]), 1e-4f));
            fov = (std::isfinite(df) && df > 0.15f && df < 3.1f) ? df : 1.22173048f;
        }
        if (!std::isfinite(aspect) || aspect <= 0.1f || aspect > 10.0f) {
            const float da = std::fabs(proj[5] / proj[0]);
            aspect = (std::isfinite(da) && da > 0.1f && da < 10.0f) ? da : (16.0f / 9.0f);
        }
        if (!std::isfinite(zNear) || !std::isfinite(zFar) || zNear <= 0.001f || zFar <= zNear) {
            float n = 0.05f, f = 512.0f;
            if (std::fabs(proj[10]) > 1e-6f && std::fabs(proj[10] + 1.0f) > 1e-6f) {
                const float cn = depthInverted ? (proj[14] / (proj[10] + 1.0f)) : (proj[14] / proj[10]);
                const float cf = depthInverted ? (proj[14] / proj[10]) : (proj[14] / (proj[10] + 1.0f));
                if (std::isfinite(cn) && std::isfinite(cf) && cn > 0.001f && cf > cn) { n = cn; f = cf; }
            }
            zNear = n;
            zFar  = f;
        }

        void* dimPtr = *reinterpret_cast<void* const*>(base + g_St.lrcDimension);
        if (core::IsReadableUserMemory(dimPtr, 512u)) {
            void** vtbl = *reinterpret_cast<void***>(dimPtr);
            if (core::IsReadableUserMemory(vtbl, (g_St.dimGetDimIdVidx + 1u) * sizeof(void*))) {
                using FnGetDimId = int32_t(__fastcall*)(void*);
                auto fn = reinterpret_cast<FnGetDimId>(vtbl[g_St.dimGetDimIdVidx]);
                if (core::IsLikelyUserPtr(reinterpret_cast<const void*>(fn), 0u)) {
                    const int32_t d = fn(dimPtr);
                    if (d >= 0 && d <= 2) dimId = d;
                }
            }
            void* weatherPtr = *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(dimPtr) + g_St.dimWeather);
            if (core::IsReadableUserMemory(weatherPtr, 80u)) {
                rainLvl = std::clamp(*reinterpret_cast<const float*>(static_cast<const uint8_t*>(weatherPtr) + g_St.weatherRainLevel), 0.0f, 1.0f);
            }
            void* lvlPtr = *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(dimPtr) + g_St.dimLevel);
            if (core::IsReadableUserMemory(lvlPtr, 64u)) {
                void** lvtbl = *reinterpret_cast<void***>(lvlPtr);
                if (core::IsReadableUserMemory(lvtbl, (g_St.levelGetTimeVidx + 1u) * sizeof(void*))) {
                    using FnGetTime = int64_t(__fastcall*)(void*);
                    auto fn = reinterpret_cast<FnGetTime>(lvtbl[g_St.levelGetTimeVidx]);
                    if (core::IsLikelyUserPtr(reinterpret_cast<const void*>(fn), 0u)) {
                        const int64_t t = fn(lvlPtr);
                        timeNorm = static_cast<float>((t % 24000ll + 24000ll) % 24000ll) / 24000.0f;
                    }
                }
            }
        }
        --g_BedrockLodSehProbeDepth;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        --g_BedrockLodSehProbeDepth;
        return;
    }

    if (!std::isfinite(pos[0]) || !std::isfinite(pos[1]) || !std::isfinite(pos[2])) return;
    g_CamChunkX.store(static_cast<int32_t>(std::floor(pos[0])) >> 4, std::memory_order_relaxed);
    g_CamChunkZ.store(static_cast<int32_t>(std::floor(pos[2])) >> 4, std::memory_order_relaxed);

    static std::atomic<bool> sLoggedFirstCam{ false };
    if (!sLoggedFirstCam.exchange(true, std::memory_order_acq_rel)) {
        core::LogFormat("INFO", "[StandaloneCam] first camera locked pos=(%.1f,%.1f,%.1f) fov=%.3f aspect=%.3f near=%.3f far=%.1f invZ=%d dim=%d",
                        pos[0], pos[1], pos[2], fov, aspect, zNear, zFar, depthInverted ? 1 : 0, dimId);
    }

    const int32_t prevDim = g_LastDimId.exchange(dimId, std::memory_order_acq_rel);
    if (prevDim != -1 && prevDim != dimId) {
        render::HorizonRenderer::Instance().OnWorldReset(dimId);
    }

    // Analytical Overworld sun/sky curve for standalone VV mode
    const float angle = timeNorm * 6.2831853f;
    const float sunSin = std::sin(angle);
    const float sunCos = std::cos(angle);
    const float dayW   = std::clamp((sunSin + 0.12f) / 0.35f, 0.0f, 1.0f);

    BedrockLodFrameInputV1 in{};
    in.structSize = sizeof(BedrockLodFrameInputV1);
    in.abiVersion = BEDROCK_MOD_INTEROP_ABI_V1;
    std::memcpy(in.viewMatrix, view, sizeof(view));
    std::memcpy(in.projMatrixUnjittered, proj, sizeof(proj));
    std::memcpy(in.cameraPos, pos, sizeof(pos));
    in.nearPlane       = std::clamp(zNear, 0.025f, 4.0f);
    in.farPlane        = std::clamp(zFar, 96.0f, 2048.0f);
    in.fovRadians      = std::clamp(fov, 0.35f, 2.2f);
    in.aspectRatio     = std::clamp(aspect, 0.3f, 4.0f);
    in.depthInverted   = depthInverted ? 1u : 0u;
    in.dimensionId     = dimId;
    in.sunDir[0]       = sunCos;
    in.sunDir[1]       = std::fabs(sunSin) > 0.05f ? std::fabs(sunSin) : 0.12f;
    in.sunDir[2]       = 0.22f;
    in.sunElevationSin = sunSin;
    in.sunRadiance[0]  = 0.12f + 1.35f * dayW;
    in.sunRadiance[1]  = 0.14f + 1.25f * dayW;
    in.sunRadiance[2]  = 0.22f + 1.10f * dayW;
    in.skyZenith[0]    = 0.03f + 0.16f * dayW;
    in.skyZenith[1]    = 0.05f + 0.38f * dayW;
    in.skyZenith[2]    = 0.12f + 0.85f * dayW;
    in.skyHorizon[0]   = 0.05f + 0.45f * dayW;
    in.skyHorizon[1]   = 0.07f + 0.62f * dayW;
    in.skyHorizon[2]   = 0.14f + 0.88f * dayW;
    in.fogColor[0]     = in.skyHorizon[0];
    in.fogColor[1]     = in.skyHorizon[1];
    in.fogColor[2]     = in.skyHorizon[2];
    in.timeOfDayNorm   = timeNorm;
    in.rainLevel       = rainLvl;
    in.detectedNativeRenderDistBlocks = std::clamp(g_SmoothedNativeChunks.load(std::memory_order_relaxed) * 16.0f, 96.0f, in.farPlane);
    in.frameIndex      = g_FrameIdx.fetch_add(1u, std::memory_order_relaxed);
    in.preExposure     = 0.85f;
    render::HorizonRenderer::Instance().UpdateFrameInput(in);
}

void __fastcall DetourPreRender(void* self, void* sc, void* params) {
    g_OrigPreRender(self, sc, params);
    ExtractAndPublishCamera(self);
}

void __fastcall DetourRender(void* self, void* actorCtx, const void* renderObj, void* ci) {
    ExtractAndPublishCamera(self);
    g_OrigRender(self, actorCtx, renderObj, ci);
}

void __fastcall DetourChunkBuild(void* self, void* rcg, bool a3, int a4, bool a5, const void* a6) {
    g_OrigChunkBld(self, rcg, a3, a4, a5, a6);
    if (!core::IsReadableUserMemory(rcg, g_St.rcgPosition + 12u)) return;
    __try {
        ++g_BedrockLodSehProbeDepth;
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
        lod::LodManager::Instance().NotifyLiveChunkBuilt(cx, cy, cz);
        --g_BedrockLodSehProbeDepth;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        --g_BedrockLodSehProbeDepth;
    }
}

void __fastcall DetourBlockChanged(
    void* self, void* src, const int32_t* pos, uint32_t layer,
    const void* blk, const void* oldBlk, int flags, const void* syncMsg, int evtTarget, void* changeSrc
) {
    g_OrigBlkChg(self, src, pos, layer, blk, oldBlk, flags, syncMsg, evtTarget, changeSrc);
    if (!core::IsReadableUserMemory(pos, 12u, 3u)) return;
    __try {
        ++g_BedrockLodSehProbeDepth;
        lod::LodManager::Instance().NotifyLiveBlockChanged(pos[0], pos[1], pos[2]);
        --g_BedrockLodSehProbeDepth;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        --g_BedrockLodSehProbeDepth;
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
