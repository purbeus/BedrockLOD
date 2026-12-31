#include "core/Settings.h"
#include "core/LogDir.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>

namespace bedrocklod::core {
namespace {

bool ProbeRunningUnderWine() noexcept {
    HMODULE hNtdll = ::GetModuleHandleW(L"ntdll.dll");
    return (hNtdll != nullptr && ::GetProcAddress(hNtdll, "wine_get_version") != nullptr);
}

bool ContainsAsciiCaseInsensitive(const std::string& hay, const char* needle) noexcept {
    if (!needle || !*needle || hay.empty()) return false;
    const size_t nLen = std::strlen(needle);
    if (nLen > hay.size()) return false;
    for (size_t i = 0u; i + nLen <= hay.size(); ++i) {
        bool match = true;
        for (size_t j = 0u; j < nLen; ++j) {
            const int a = std::tolower(static_cast<unsigned char>(hay[i + j]));
            const int b = std::tolower(static_cast<unsigned char>(needle[j]));
            if (a != b) { match = false; break; }
        }
        if (match) return true;
    }
    return false;
}

bool EnvVarIsOne(const wchar_t* name) noexcept {
    wchar_t buf[16]{};
    const DWORD n = ::GetEnvironmentVariableW(name, buf, static_cast<DWORD>(std::size(buf)));
    return (n > 0u && buf[0] == L'1');
}

bool ExtractBool(const std::string& txt, const char* key, bool& out) {
    const std::string needle = std::string("\"") + key + "\"";
    size_t p = txt.find(needle);
    if (p == std::string::npos) return false;
    p = txt.find(':', p + needle.size());
    if (p == std::string::npos) return false;
    ++p;
    while (p < txt.size() && (txt[p] == ' ' || txt[p] == '\t')) ++p;
    if (txt.compare(p, 4u, "true") == 0) { out = true; return true; }
    if (txt.compare(p, 5u, "false") == 0) { out = false; return true; }
    return false;
}

bool ExtractInt(const std::string& txt, const char* key, int& out) {
    const std::string needle = std::string("\"") + key + "\"";
    size_t p = txt.find(needle);
    if (p == std::string::npos) return false;
    p = txt.find(':', p + needle.size());
    if (p == std::string::npos) return false;
    ++p;
    char* endP = nullptr;
    const long v = std::strtol(txt.c_str() + p, &endP, 10);
    if (endP == txt.c_str() + p) return false;
    out = static_cast<int>(v);
    return true;
}

bool ExtractFloat(const std::string& txt, const char* key, float& out) {
    const std::string needle = std::string("\"") + key + "\"";
    size_t p = txt.find(needle);
    if (p == std::string::npos) return false;
    p = txt.find(':', p + needle.size());
    if (p == std::string::npos) return false;
    ++p;
    char* endP = nullptr;
    const float v = std::strtof(txt.c_str() + p, &endP);
    if (endP == txt.c_str() + p || !std::isfinite(v)) return false;
    out = v;
    return true;
}

void Clamp(BedrockLodSettings& s) noexcept {
    if (s.lodRenderDistanceChunks <= 0) {
        s.lodRenderDistanceChunks = 0; // Explicit Auto by VRAM tier (128ch LowVram4GB, 256ch Desktop8GB+)
    } else {
        s.lodRenderDistanceChunks = std::clamp(s.lodRenderDistanceChunks, 32, 512);
    }
    if (s.nativeDistOverrideChunks <= 0) {
        s.nativeDistOverrideChunks = 0;
    } else {
        s.nativeDistOverrideChunks = std::clamp(s.nativeDistOverrideChunks, 6, 64);
    }
    auto finClamp = [](float v, float lo, float hi, float def) noexcept -> float {
        return std::isfinite(v) ? std::clamp(v, lo, hi) : def;
    };
    s.distantShadowStrength = finClamp(s.distantShadowStrength, 0.0f, 1.0f, 0.85f);
    s.fogDensityScale       = finClamp(s.fogDensityScale, 0.0f, 2.5f, 1.0f);
    s.fadeWidthChunks       = finClamp(s.fadeWidthChunks, 0.5f, 4.0f, 1.5f);
    s.standaloneExposure    = finClamp(s.standaloneExposure, 0.05f, 1.50f, 0.25f);
    s.planetaryCurvatureStrength = finClamp(s.planetaryCurvatureStrength, 0.0f, 3.0f, 1.0f);
    if (s.hostGenCacheCapMb <= 0) {
        s.hostGenCacheCapMb = 0;
    } else {
        s.hostGenCacheCapMb = std::clamp(s.hostGenCacheCapMb, 32, 2048);
    }
}

} // namespace

void ApplyHandheld15WPreset(BedrockLodSettings& s) noexcept {
    s.handheld15W                   = true;
    s.enabled                       = true;
    s.lodRenderDistanceChunks       = 128;   // 128ch LOD (2.0 km)
    s.simulate4GbLaptopMode         = true;  // Locks LowVram4GB: 64 MB quad arena + 1024^2 D16 amortized shadows
    s.enableDistantShadows          = true;  // Amortized 1024^2 D16 shadows
    s.distantShadowStrength         = 0.65f;
    s.hostGenCacheCapMb             = 128;
    s.enableLodWaterReflections     = false; // Trim fragment ALU for <= 1.0 ms LOD GPU @ 15W
    s.enableMicroSurfaceDetail      = false;
    s.enableProceduralFlora         = false;
    s.enableCloudShadows            = true;
    s.enableBackgroundSeeder        = true;
    s.enableHostWorldGen            = true;
}

SettingsManager& SettingsManager::Instance() noexcept {
    static SettingsManager* sInst = new SettingsManager();
    return *sInst;
}

void SettingsManager::Initialize() noexcept {
    std::lock_guard<std::mutex> lock(mMutex);
    mSettingsPath = GetLogDir() / L"bedrocklod_settings.json";
    std::ifstream ifs(mSettingsPath, std::ios::in | std::ios::binary);
    if (ifs.is_open()) {
        std::ostringstream ss;
        ss << ifs.rdbuf();
        const std::string txt = ss.str();
        ExtractBool(txt, "enabled", mSettings.enabled);
        ExtractInt(txt, "lodRenderDistanceChunks", mSettings.lodRenderDistanceChunks);
        ExtractInt(txt, "nativeDistOverrideChunks", mSettings.nativeDistOverrideChunks);
        ExtractBool(txt, "enableDistantShadows", mSettings.enableDistantShadows);
        ExtractFloat(txt, "distantShadowStrength", mSettings.distantShadowStrength);
        ExtractFloat(txt, "fogDensityScale", mSettings.fogDensityScale);
        ExtractFloat(txt, "fadeWidthChunks", mSettings.fadeWidthChunks);
        ExtractFloat(txt, "standaloneExposure", mSettings.standaloneExposure);
        ExtractBool(txt, "enableBackgroundSeeder", mSettings.enableBackgroundSeeder);
        ExtractBool(txt, "enableHostWorldGen", mSettings.enableHostWorldGen);
        ExtractInt(txt, "hostGenCacheCapMb", mSettings.hostGenCacheCapMb);
        ExtractBool(txt, "hideNetherCeiling", mSettings.hideNetherCeiling);
        ExtractBool(txt, "simulate4GbLaptopMode", mSettings.simulate4GbLaptopMode);
        ExtractBool(txt, "handheld15W", mSettings.handheld15W);
        ExtractBool(txt, "enableLodWaterRipples", mSettings.enableLodWaterRipples);
        ExtractBool(txt, "enableLodWaterDepthAbsorption", mSettings.enableLodWaterDepthAbsorption);
        ExtractBool(txt, "enableLodWaterReflections", mSettings.enableLodWaterReflections);
        ExtractBool(txt, "enableProceduralFlora", mSettings.enableProceduralFlora);
        ExtractBool(txt, "enableMicroSurfaceDetail", mSettings.enableMicroSurfaceDetail);
        ExtractBool(txt, "enableGeneratedTrees", mSettings.enableGeneratedTrees);
        ExtractBool(txt, "enableDimensionFlora", mSettings.enableDimensionFlora);
        ExtractBool(txt, "enableDistantEmissiveGlow", mSettings.enableDistantEmissiveGlow);
        ExtractBool(txt, "enableCloudShadows", mSettings.enableCloudShadows);
        ExtractBool(txt, "enablePlanetaryCurvature", mSettings.enablePlanetaryCurvature);
        ExtractFloat(txt, "planetaryCurvatureStrength", mSettings.planetaryCurvatureStrength);
        Clamp(mSettings);
    }
    const bool underWine = ProbeRunningUnderWine();
    const bool steamDeck = EnvVarIsOne(L"SteamDeck") || EnvVarIsOne(L"STEAM_DECK");
    mStandaloneInfo.runningUnderWine  = underWine;
    mStandaloneInfo.isRadvOrDeck      = steamDeck;
    mStandaloneInfo.handheldSuggested = underWine || steamDeck;
}

BedrockLodSettings SettingsManager::Snapshot() const noexcept {
    std::lock_guard<std::mutex> lock(mMutex);
    return mSettings;
}

void SettingsManager::Update(const BedrockLodSettings& next, bool saveToDisk) noexcept {
    BedrockLodSettings c = next;
    Clamp(c);
    {
        std::lock_guard<std::mutex> lock(mMutex);
        mSettings = c;
    }
    if (saveToDisk) Save();
}

void SettingsManager::ApplyHandheld15WPreset(bool enable, bool saveToDisk) noexcept {
    BedrockLodSettings next = Snapshot();
    if (enable) {
        bedrocklod::core::ApplyHandheld15WPreset(next);
    } else {
        next.handheld15W = false;
    }
    Update(next, saveToDisk);
}

bool SettingsManager::Save() const noexcept {
    BedrockLodSettings s{};
    std::filesystem::path path;
    {
        std::lock_guard<std::mutex> lock(mMutex);
        s    = mSettings;
        path = mSettingsPath;
    }
    if (path.empty()) return false;
    std::error_code ec;
    const std::filesystem::path tmp = path.wstring() + L".tmp." + std::to_wstring(GetCurrentProcessId());
    {
        std::ofstream out(tmp, std::ios::out | std::ios::trunc | std::ios::binary);
        if (!out.is_open()) return false;
        auto bStr = [](bool v) { return v ? "true" : "false"; };
        out << "{\n";
        out << "  \"enabled\": " << bStr(s.enabled) << ",\n";
        out << "  \"lodRenderDistanceChunks\": " << s.lodRenderDistanceChunks << ",\n";
        out << "  \"nativeDistOverrideChunks\": " << s.nativeDistOverrideChunks << ",\n";
        out << "  \"enableDistantShadows\": " << bStr(s.enableDistantShadows) << ",\n";
        out << "  \"distantShadowStrength\": " << s.distantShadowStrength << ",\n";
        out << "  \"fogDensityScale\": " << s.fogDensityScale << ",\n";
        out << "  \"fadeWidthChunks\": " << s.fadeWidthChunks << ",\n";
        out << "  \"standaloneExposure\": " << s.standaloneExposure << ",\n";
        out << "  \"enableBackgroundSeeder\": " << bStr(s.enableBackgroundSeeder) << ",\n";
        out << "  \"enableHostWorldGen\": " << bStr(s.enableHostWorldGen) << ",\n";
        out << "  \"hostGenCacheCapMb\": " << s.hostGenCacheCapMb << ",\n";
        out << "  \"hideNetherCeiling\": " << bStr(s.hideNetherCeiling) << ",\n";
        out << "  \"simulate4GbLaptopMode\": " << bStr(s.simulate4GbLaptopMode) << ",\n";
        out << "  \"handheld15W\": " << bStr(s.handheld15W) << ",\n";
        out << "  \"enableLodWaterRipples\": " << bStr(s.enableLodWaterRipples) << ",\n";
        out << "  \"enableLodWaterDepthAbsorption\": " << bStr(s.enableLodWaterDepthAbsorption) << ",\n";
        out << "  \"enableLodWaterReflections\": " << bStr(s.enableLodWaterReflections) << ",\n";
        out << "  \"enableProceduralFlora\": " << bStr(s.enableProceduralFlora) << ",\n";
        out << "  \"enableMicroSurfaceDetail\": " << bStr(s.enableMicroSurfaceDetail) << ",\n";
        out << "  \"enableGeneratedTrees\": " << bStr(s.enableGeneratedTrees) << ",\n";
        out << "  \"enableDimensionFlora\": " << bStr(s.enableDimensionFlora) << ",\n";
        out << "  \"enableDistantEmissiveGlow\": " << bStr(s.enableDistantEmissiveGlow) << ",\n";
        out << "  \"enableCloudShadows\": " << bStr(s.enableCloudShadows) << ",\n";
        out << "  \"enablePlanetaryCurvature\": " << bStr(s.enablePlanetaryCurvature) << ",\n";
        out << "  \"planetaryCurvatureStrength\": " << s.planetaryCurvatureStrength << "\n";
        out << "}\n";
        out.flush();
        if (!out.good()) {
            out.close();
            std::filesystem::remove(tmp, ec);
            return false;
        }
    }
    if (!MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        std::filesystem::remove(tmp, ec);
        return false;
    }
    return true;
}

LodTelemetry SettingsManager::Telemetry() const noexcept {
    std::lock_guard<std::mutex> lock(mMutex);
    return mTelemetry;
}

void SettingsManager::SetTelemetry(const LodTelemetry& t) noexcept {
    std::lock_guard<std::mutex> lock(mMutex);
    mTelemetry = t;
}

void SettingsManager::DetectRuntimeEnvironment(const wchar_t* adapterDescOpt) noexcept {
    const bool underWine = ProbeRunningUnderWine();
    bool radvOrDeck = EnvVarIsOne(L"SteamDeck") || EnvVarIsOne(L"STEAM_DECK");
    std::string adapterUtf8;
    if (adapterDescOpt != nullptr && adapterDescOpt[0] != L'\0') {
        const int n = ::WideCharToMultiByte(CP_UTF8, 0, adapterDescOpt, -1, nullptr, 0, nullptr, nullptr);
        if (n > 1) {
            adapterUtf8.resize(static_cast<size_t>(n - 1));
            ::WideCharToMultiByte(CP_UTF8, 0, adapterDescOpt, -1, adapterUtf8.data(), n, nullptr, nullptr);
        }
        if (ContainsAsciiCaseInsensitive(adapterUtf8, "AMD Custom GPU 0405") ||
            ContainsAsciiCaseInsensitive(adapterUtf8, "AMD Custom GPU 0932") ||
            ContainsAsciiCaseInsensitive(adapterUtf8, "VanGogh") ||
            ContainsAsciiCaseInsensitive(adapterUtf8, "Sephiroth") ||
            ContainsAsciiCaseInsensitive(adapterUtf8, "RADV")) {
            radvOrDeck = true;
        }
    }
    std::lock_guard<std::mutex> lock(mMutex);
    mStandaloneInfo.runningUnderWine  = underWine;
    mStandaloneInfo.isRadvOrDeck      = mStandaloneInfo.isRadvOrDeck || radvOrDeck;
    mStandaloneInfo.handheldSuggested = mStandaloneInfo.runningUnderWine || mStandaloneInfo.isRadvOrDeck;
    if (!adapterUtf8.empty()) {
        std::snprintf(mStandaloneInfo.adapterName, sizeof(mStandaloneInfo.adapterName), "%s", adapterUtf8.c_str());
    }
}

void SettingsManager::SetStandaloneModeInfo(
    StandalonePipelineMode mode,
    uint32_t               colorFmt,
    uint32_t               depthFmt,
    uint32_t               width,
    uint32_t               height
) noexcept {
    std::lock_guard<std::mutex> lock(mMutex);
    mStandaloneInfo.pipelineMode = mode;
    mStandaloneInfo.colorFormat  = colorFmt;
    mStandaloneInfo.depthFormat  = depthFmt;
    mStandaloneInfo.targetW      = width;
    mStandaloneInfo.targetH      = height;
}

StandaloneModeInfo SettingsManager::GetStandaloneModeInfo() const noexcept {
    std::lock_guard<std::mutex> lock(mMutex);
    return mStandaloneInfo;
}

VramTier SettingsManager::ResolveActiveVramTier(uint64_t dedicatedVramBytes, uint32_t hostTierHint) const noexcept {
    const auto s = Snapshot();
    if (s.simulate4GbLaptopMode || s.handheld15W || hostTierHint != 0u) return VramTier::LowVram4GB;
    {
        std::lock_guard<std::mutex> lock(mMutex);
        if (mStandaloneInfo.isRadvOrDeck) return VramTier::LowVram4GB;
    }
    if (dedicatedVramBytes > 0ull && dedicatedVramBytes <= (5120ull * 1024ull * 1024ull)) {
        return VramTier::LowVram4GB;
    }
    return VramTier::Desktop8GBPlus;
}

int SettingsManager::EffectiveLodChunks(const BedrockLodSettings& s, VramTier tier) const noexcept {
    if (s.lodRenderDistanceChunks > 0) {
        return std::clamp(s.lodRenderDistanceChunks, 32, (tier == VramTier::LowVram4GB) ? 256 : 512);
    }
    bool isDeckHandheld = s.handheld15W;
    if (!isDeckHandheld) {
        std::lock_guard<std::mutex> lock(mMutex);
        isDeckHandheld = mStandaloneInfo.isRadvOrDeck;
    }
    if (isDeckHandheld) return 96;
    return (tier == VramTier::LowVram4GB) ? 128 : 256;
}

} // namespace bedrocklod::core
