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
    // Read-only + dwShareMode=0 reliably yields ERROR_SHARING_VIOLATION / ERROR_LOCK_VIOLATION
    // when Minecraft holds db/LOCK, without failing with ERROR_ACCESS_DENIED under AppContainer.
    HANDLE h = ::CreateFileW(p.c_str(), GENERIC_READ, 0u, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        ::CloseHandle(h);
        return false; // We could open it exclusively -> Minecraft does NOT hold the lock!
    }
    const DWORD err = ::GetLastError();
    return (err == ERROR_SHARING_VIOLATION || err == ERROR_LOCK_VIOLATION);
}

std::filesystem::file_time_type ComputeWorldLastWriteTime(
    const std::filesystem::path& worldDir,
    const std::filesystem::path& dbDir
) noexcept {
    std::error_code ec;
    auto bestTime = std::filesystem::last_write_time(dbDir, ec);
    bool hasTime  = !ec;

    auto consider = [&](const std::filesystem::path& p) noexcept {
        std::error_code tec;
        const auto t = std::filesystem::last_write_time(p, tec);
        if (!tec && (!hasTime || t > bestTime)) {
            bestTime = t;
            hasTime  = true;
        }
    };

    consider(worldDir / L"level.dat");
    consider(dbDir / L"CURRENT");
    for (const auto& entry : std::filesystem::directory_iterator(dbDir, ec)) {
        if (!entry.is_regular_file(ec)) continue;
        const auto fn = entry.path().filename().wstring();
        if (fn.rfind(L"MANIFEST-", 0) == 0 ||
            (fn.size() >= 4u && fn.compare(fn.size() - 4u, 4u, L".log") == 0)) {
            consider(entry.path());
        }
    }
    return bestTime;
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
            if (!locked) continue; // Never latch an unlocked/closed world (prevents stale world after menu_exit!)

            const auto mtime = ComputeWorldLastWriteTime(e.path(), dbDir);
            if (!foundLocked || mtime > bestTime) {
                foundLocked      = true;
                bestTime         = mtime;
                best.worldDir    = e.path();
                best.worldKey    = e.path().filename().string();
                best.worldName   = lod::BedrockLevelDbReader::ReadWorldName(e.path());
                best.isLocalSave = true;
                best.isLocked    = true;
            }
        }
    }
    // When on the main menu (no db/LOCK held) or on a remote server, leave worldKey empty
    // so LodManager does not latch a previously closed world's cache!
    return best;
}

} // namespace bedrocklod::bedrock
