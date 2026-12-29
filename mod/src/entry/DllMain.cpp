#include "bedrock/BedrockOffsets.h"
#include "bedrock/WorldHook.h"
#include "core/LogDir.h"
#include "core/Logger.h"
#include "core/Settings.h"
#include "d3d12/StandaloneD3D12Hook.h"
#include "interop/BedrockModInteropV1.h"
#include "lod/LodManager.h"
#include "render/HorizonRenderer.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#include <cstdio>

namespace {

PVOID                          g_VehHandle    = nullptr;
const VibrantPtInteropHostV1*  g_VibrantHost  = nullptr;
BedrockLodProviderV1           g_Provider{};
bool                           g_InteropMode  = false;

struct CachedModuleRange {
    uintptr_t base = 0u;
    uintptr_t end  = 0u;
    char      name[32]{};
};
CachedModuleRange g_VehModRanges[4]{};
uint32_t          g_VehModRangeCount = 0u;

void CacheModuleRangeForVeh(HMODULE hMod, const char* tag) noexcept {
    if (hMod == nullptr || tag == nullptr || g_VehModRangeCount >= 4u) return;
    const auto* base = reinterpret_cast<const uint8_t*>(hMod);
    const auto* dos  = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return;
    auto& dst = g_VehModRanges[g_VehModRangeCount++];
    dst.base = reinterpret_cast<uintptr_t>(hMod);
    dst.end  = dst.base + static_cast<uintptr_t>(nt->OptionalHeader.SizeOfImage);
    std::snprintf(dst.name, sizeof(dst.name), "%s", tag);
}

LONG CALLBACK BedrockLodVehHandler(PEXCEPTION_POINTERS info) noexcept {
    if (!info || !info->ExceptionRecord) return EXCEPTION_CONTINUE_SEARCH;
    if (g_BedrockLodSehProbeDepth.load(std::memory_order_relaxed) > 0) return EXCEPTION_CONTINUE_SEARCH;
    const DWORD code = info->ExceptionRecord->ExceptionCode;
    if (code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_ILLEGAL_INSTRUCTION &&
        code != EXCEPTION_INT_DIVIDE_BY_ZERO && code != 0xC0000409u) {
        return EXCEPTION_CONTINUE_SEARCH;
    }

    // S-05: Never call GetModuleHandleExA/GetModuleFileNameA (loader lock!) inside VEH; match cached ranges lock-free
    const uintptr_t addr = reinterpret_cast<uintptr_t>(info->ExceptionRecord->ExceptionAddress);
    const char* modName = "<unknown>";
    uintptr_t rva = addr;
    for (uint32_t i = 0u; i < g_VehModRangeCount; ++i) {
        if (addr >= g_VehModRanges[i].base && addr < g_VehModRanges[i].end) {
            modName = g_VehModRanges[i].name;
            rva     = addr - g_VehModRanges[i].base;
            break;
        }
    }
    HANDLE hFile = ::CreateFileW(bedrocklod::core::CrashLogPathW(), FILE_APPEND_DATA,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile != INVALID_HANDLE_VALUE) {
        char buf[512]{};
        const int len = std::snprintf(buf, sizeof(buf), "CRASH code=0x%08lX mod=\"%s\"+0x%llX\r\n",
                                      static_cast<unsigned long>(code), modName, static_cast<unsigned long long>(rva));
        DWORD wr = 0u;
        if (len > 0) ::WriteFile(hFile, buf, static_cast<DWORD>(len), &wr, nullptr);
        ::CloseHandle(hFile);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

// --- C-ABI Provider Callbacks (invoked by VibrantPT when co-loaded) ---
void ProvOnDeviceReady(void*, ID3D12Device* dev, ID3D12CommandQueue* q) {
    const uint32_t tierHint = (g_VibrantHost && g_VibrantHost->GetVramTier) ? g_VibrantHost->GetVramTier() : 0u;
    bedrocklod::render::HorizonRenderer::Instance().Initialize(dev, q, tierHint);
}

void ProvOnCameraAndEnv(void*, const BedrockLodFrameInputV1* input) {
    if (input) bedrocklod::render::HorizonRenderer::Instance().UpdateFrameInput(*input);
}

void ProvOnChunkBuilt(void*, int32_t cx, int32_t cy, int32_t cz, void* chunkSource) {
    bedrocklod::lod::LodManager::Instance().NotifyLiveChunkBuilt(cx, cy, cz, chunkSource);
}

void ProvOnBlockChanged(void*, int32_t bx, int32_t by, int32_t bz, void* chunkSource) {
    bedrocklod::lod::LodManager::Instance().NotifyLiveBlockChanged(bx, by, bz, chunkSource);
}

void ProvOnWorldReset(void*, int32_t newDimId) {
    bedrocklod::render::HorizonRenderer::Instance().OnWorldReset(newDimId);
}

void ProvRecordLodPasses(void*, ID3D12Device* dev, ID3D12GraphicsCommandList* cmdList,
                         const BedrockLodRenderContextV1* ctx, BedrockLodOutputsV1* out) {
    if (!dev || !cmdList || !ctx || !out) return;
    bedrocklod::render::HorizonRenderer::Instance().RecordLodPasses(dev, cmdList, *ctx, *out, true);
}

void ProvOnDrawImGuiSection(void*, const BedrockLodUiApiV1* ui) {
    bedrocklod::render::HorizonRenderer::Instance().DrawSettingsUi(ui);
}

void ProvOnBeforeResize(void*) {
    bedrocklod::render::HorizonRenderer::Instance().OnBeforeResize();
}

void ProvOnShutdown(void*, uint32_t processTerminating) {
    bedrocklod::render::HorizonRenderer::Instance().Shutdown(processTerminating != 0u);
}

void ProvOnLiveChunkSnapshot(const BedrockLodLiveChunkV1* snapshot) {
    if (snapshot) {
        bedrocklod::lod::LodManager::Instance().OnLiveChunkSnapshot(*snapshot);
    }
}

DWORD WINAPI BedrockLodInitThread(LPVOID lpParam) {
    // S-06: Pin BedrockLOD.dll for process lifetime to prevent DLL_PROCESS_DETACH loader-lock UAF
    if (auto hSelf = static_cast<HMODULE>(lpParam)) {
        HMODULE hPinned = nullptr;
        ::GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
            reinterpret_cast<LPCWSTR>(hSelf),
            &hPinned
        );
    }

    bedrocklod::core::InitLogger(true);
    bedrocklod::core::LogInfo("BedrockLOD worker init started");
    bedrocklod::core::SettingsManager::Instance().Initialize();

    // 1. Detect VibrantPT.dll for zero-collision C-ABI Interop Mode!
    // If BedrockInjector.dll is present, poll briefly so arbitrary DLL load order never falls into Standalone mode by race.
    HMODULE hVibrant = ::GetModuleHandleW(L"VibrantPT.dll");
    if (hVibrant == nullptr && ::GetModuleHandleW(L"BedrockInjector.dll") != nullptr) {
        for (int waitIdx = 0; waitIdx < 12 && hVibrant == nullptr; ++waitIdx) {
            ::Sleep(50u);
            hVibrant = ::GetModuleHandleW(L"VibrantPT.dll");
        }
    }
    if (hVibrant != nullptr) {
        auto queryFn = reinterpret_cast<PFN_VibrantPT_QueryInteropV1>(::GetProcAddress(hVibrant, "VibrantPT_QueryInteropV1"));
        if (queryFn != nullptr) {
            const VibrantPtInteropHostV1* host = queryFn(BEDROCK_MOD_INTEROP_ABI_V1);
            if (host != nullptr && host->abiVersion == BEDROCK_MOD_INTEROP_ABI_V1 && host->RegisterLodProvider != nullptr) {
                // Wait briefly (up to 3s) for VibrantPT's worker thread to finish initializing
                for (int w = 0; w < 60 && host->IsHostReady && host->IsHostReady() == 0u; ++w) {
                    ::Sleep(50u);
                }
                g_VibrantHost = host;
                g_Provider.structSize          = sizeof(BedrockLodProviderV1);
                g_Provider.abiVersion          = BEDROCK_MOD_INTEROP_ABI_V1;
                g_Provider.userData            = nullptr;
                g_Provider.OnDeviceReady       = &ProvOnDeviceReady;
                g_Provider.OnCameraAndEnv      = &ProvOnCameraAndEnv;
                g_Provider.OnChunkBuilt        = &ProvOnChunkBuilt;
                g_Provider.OnBlockChanged      = &ProvOnBlockChanged;
                g_Provider.OnWorldReset        = &ProvOnWorldReset;
                g_Provider.RecordLodPasses     = &ProvRecordLodPasses;
                g_Provider.OnDrawImGuiSection  = &ProvOnDrawImGuiSection;
                g_Provider.OnBeforeResize      = &ProvOnBeforeResize;
                g_Provider.OnShutdown          = &ProvOnShutdown;
                g_Provider.OnLiveChunkSnapshot = &ProvOnLiveChunkSnapshot;

                if (host->RegisterLodProvider(&g_Provider) != 0) {
                    g_InteropMode = true;
                    bedrocklod::core::LogInfo("BedrockLOD initialized in VibrantPT C-ABI Interop Mode (zero competing D3D12/camera/ImGui hooks)");
                    return 0u;
                }
            }
        }
    }

    // 2. Standalone Mode (VibrantPT absent): install passive Vibrant Visuals CMD[70] D3D12 hook + camera hooks + F9 overlay
    bedrocklod::bedrock::BedrockOffsets offsets;
    offsets.Load(bedrocklod::core::GetModuleDir());
    bedrocklod::d3d12::StandaloneD3D12Hook::Instance().Install();
    bedrocklod::bedrock::WorldHook::Instance().Install(offsets);
    bedrocklod::core::LogInfo("BedrockLOD initialized in Standalone Vibrant Visuals Mode (F9 overlay active)");
    return 0u;
}

} // namespace

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ulReason, LPVOID lpReserved) {
    switch (ulReason) {
    case DLL_PROCESS_ATTACH: {
        ::DisableThreadLibraryCalls(hModule);
        CacheModuleRangeForVeh(::GetModuleHandleW(nullptr), "Minecraft.Windows.exe");
        CacheModuleRangeForVeh(hModule, "BedrockLOD.dll");
        // Skip duplicate VEH when priority-5 BedrockInjector.dll owns the unified VEH crash logger
        if (::GetModuleHandleW(L"BedrockInjector.dll") == nullptr) {
            g_VehHandle = ::AddVectoredExceptionHandler(1u, &BedrockLodVehHandler);
        }
        HANDLE th = ::CreateThread(nullptr, 0u, &BedrockLodInitThread, hModule, 0u, nullptr);
        if (th != nullptr) ::CloseHandle(th);
        break;
    }
    case DLL_PROCESS_DETACH: {
        if (g_VehHandle != nullptr) {
            ::RemoveVectoredExceptionHandler(g_VehHandle);
            g_VehHandle = nullptr;
        }
        const bool terminating = (lpReserved != nullptr) || bedrocklod::core::IsProcessTerminating();
        if (g_InteropMode && g_VibrantHost && g_VibrantHost->UnregisterLodProvider && !terminating) {
            g_VibrantHost->UnregisterLodProvider(&g_Provider);
        }
        if (!g_InteropMode) {
            bedrocklod::bedrock::WorldHook::Instance().Uninstall();
            bedrocklod::d3d12::StandaloneD3D12Hook::Instance().Uninstall();
        }
        bedrocklod::render::HorizonRenderer::Instance().Shutdown(terminating);
        break;
    }
    default:
        break;
    }
    return TRUE;
}
