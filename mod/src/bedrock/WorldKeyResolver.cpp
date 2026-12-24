#include "bedrock/WorldKeyResolver.h"
#include "lod/BedrockLevelDbReader.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>

#include <vector>

namespace bedrocklod::bedrock {
namespace {

bool IsFileExclusivelyLocked(const std::filesystem::path& p) noexcept {
    HANDLE h = ::CreateFileW(p.c_str(), GENERIC_READ | GENERIC_WRITE, 0u, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        ::CloseHandle(h);
        return false; // We could open it exclusively -> Minecraft does NOT hold the lock!
    }
    const DWORD err = ::GetLastError();
    return (err == ERROR_SHARING_VIOLATION || err == ERROR_LOCK_VIOLATION);
}

std::vector<std::filesystem::path> FindWorldsRoots() {
    std::vector<std::filesystem::path> roots;
    std::error_code ec;

    wchar_t appData[MAX_PATH]{};
    if (::GetEnvironmentVariableW(L"APPDATA", appData, MAX_PATH) > 0u) {
        const auto usersDir = std::filesystem::path(appData) / L"Minecraft Bedrock" / L"Users";
        if (std::filesystem::is_directory(usersDir, ec)) {
            for (const auto& u : std::filesystem::directory_iterator(usersDir, ec)) {
                const auto mw = u.path() / L"games" / L"com.mojang" / L"minecraftWorlds";
                if (std::filesystem::is_directory(mw, ec)) roots.push_back(mw);
            }
        }
    }
    wchar_t localApp[MAX_PATH]{};
    if (::GetEnvironmentVariableW(L"LOCALAPPDATA", localApp, MAX_PATH) > 0u) {
        const auto uwp = std::filesystem::path(localApp) / L"Packages" / L"Microsoft.MinecraftUWP_8wekyb3d8bbwe" /
                         L"LocalState" / L"games" / L"com.mojang" / L"minecraftWorlds";
        if (std::filesystem::is_directory(uwp, ec)) roots.push_back(uwp);
    }
    return roots;
}

} // namespace

ActiveWorldInfo WorldKeyResolver::DetectActiveLocalWorld() noexcept {
    ActiveWorldInfo best{};
    std::error_code ec;
    std::filesystem::file_time_type bestTime{};
    bool foundLocked = false;

    for (const auto& root : FindWorldsRoots()) {
        for (const auto& e : std::filesystem::directory_iterator(root, ec)) {
            if (!e.is_directory(ec)) continue;
            const auto dbDir = e.path() / L"db";
            if (!std::filesystem::is_directory(dbDir, ec)) continue;
            const auto lockPath = dbDir / L"LOCK";
            const bool locked = std::filesystem::exists(lockPath, ec) && IsFileExclusivelyLocked(lockPath);
            auto mtime = std::filesystem::last_write_time(dbDir, ec);
            if (locked) {
                if (!foundLocked || mtime > bestTime) {
                    foundLocked = true;
                    bestTime    = mtime;
                    best.worldDir    = e.path();
                    best.worldKey    = e.path().filename().string();
                    best.worldName   = lod::BedrockLevelDbReader::ReadWorldName(e.path());
                    best.isLocalSave = true;
                }
            } else if (!foundLocked && (best.worldDir.empty() || mtime > bestTime)) {
                bestTime = mtime;
                best.worldDir    = e.path();
                best.worldKey    = e.path().filename().string();
                best.worldName   = lod::BedrockLevelDbReader::ReadWorldName(e.path());
                best.isLocalSave = true;
            }
        }
    }
    if (best.worldKey.empty()) {
        best.worldKey    = "remote_world";
        best.worldName   = "Remote/Realm";
        best.isLocalSave = false;
    }
    return best;
}

} // namespace bedrocklod::bedrock
