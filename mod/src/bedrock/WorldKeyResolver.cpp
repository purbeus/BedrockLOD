#include "bedrock/WorldKeyResolver.h"
#include "core/Logger.h"
#include "lod/BedrockLevelDbReader.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>

#include <algorithm>
#include <cwctype>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace bedrocklod::bedrock {
namespace {

std::mutex                                  g_BaselineMutex;
std::unordered_map<std::string, uint64_t>   g_MenuBaselineMtimes;
std::mutex                                  g_DiagMutex;
std::string                                 g_LastDiagSig;

inline uint64_t FileTimeToTicks(const std::filesystem::file_time_type& ft) noexcept {
    return static_cast<uint64_t>(ft.time_since_epoch().count());
}

// Signal 1: db/LOCK exclusive RW open probe -> ERROR_SHARING_VIOLATION / ERROR_LOCK_VIOLATION
bool ProbeLockExclusiveRW(const std::filesystem::path& lockPath, DWORD& outErr) noexcept {
    outErr = 0u;
    HANDLE h = ::CreateFileW(
        lockPath.c_str(), GENERIC_READ | GENERIC_WRITE, 0u, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr
    );
    if (h != INVALID_HANDLE_VALUE) {
        ::CloseHandle(h);
        return false;
    }
    outErr = ::GetLastError();
    return (outErr == ERROR_SHARING_VIOLATION || outErr == ERROR_LOCK_VIOLATION);
}

// Signal 2: db/LOCK byte-range LockFileEx probe -> ERROR_LOCK_VIOLATION proves Minecraft holds byte-range lock
bool ProbeLockFileEx(const std::filesystem::path& lockPath, DWORD& outErr) noexcept {
    outErr = 0u;
    HANDLE h = ::CreateFileW(
        lockPath.c_str(), GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr
    );
    if (h == INVALID_HANDLE_VALUE) {
        outErr = ::GetLastError();
        return (outErr == ERROR_SHARING_VIOLATION || outErr == ERROR_LOCK_VIOLATION);
    }
    OVERLAPPED ov{};
    const BOOL acquired = ::LockFileEx(h, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0u, 1u, 0u, &ov);
    if (acquired) {
        ::UnlockFileEx(h, 0u, 1u, 0u, &ov);
        ::CloseHandle(h);
        return false;
    }
    outErr = ::GetLastError();
    ::CloseHandle(h);
    return (outErr == ERROR_LOCK_VIOLATION || outErr == ERROR_SHARING_VIOLATION);
}

// Signal 3: Active LevelDB WAL db/*.log write-share probe -> ERROR_SHARING_VIOLATION proves open WAL writer
bool ProbeActiveWalLog(const std::filesystem::path& newestLogPath, DWORD& outErr) noexcept {
    outErr = 0u;
    if (newestLogPath.empty()) return false;
    HANDLE h = ::CreateFileW(
        newestLogPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr
    );
    if (h != INVALID_HANDLE_VALUE) {
        ::CloseHandle(h);
        return false;
    }
    outErr = ::GetLastError();
    return (outErr == ERROR_SHARING_VIOLATION || outErr == ERROR_LOCK_VIOLATION);
}

uint64_t ComputeWorldLastWriteTicks(
    const std::filesystem::path& worldDir,
    const std::filesystem::path& dbDir,
    std::filesystem::path&       outNewestWalLog
) noexcept {
    outNewestWalLog.clear();
    std::error_code ec;
    uint64_t bestTicks   = 0ull;
    uint64_t newestWalTs = 0ull;

    auto consider = [&](const std::filesystem::path& p) noexcept -> uint64_t {
        std::error_code tec;
        const auto t = std::filesystem::last_write_time(p, tec);
        if (!tec) {
            const uint64_t tk = FileTimeToTicks(t);
            if (tk > bestTicks) bestTicks = tk;
            return tk;
        }
        return 0ull;
    };

    consider(dbDir);
    consider(worldDir / L"level.dat");
    consider(dbDir / L"CURRENT");
    for (const auto& entry : std::filesystem::directory_iterator(dbDir, ec)) {
        if (!entry.is_regular_file(ec)) continue;
        const auto fn = entry.path().filename().wstring();
        const bool isManifest = (fn.rfind(L"MANIFEST-", 0) == 0);
        const bool isLog      = (fn.size() >= 4u && fn.compare(fn.size() - 4u, 4u, L".log") == 0);
        if (isManifest || isLog) {
            const uint64_t tk = consider(entry.path());
            if (isLog && (outNewestWalLog.empty() || tk >= newestWalTs)) {
                newestWalTs     = tk;
                outNewestWalLog = entry.path();
            }
        }
    }
    return bestTicks;
}

std::wstring NormalizeLower(const std::filesystem::path& p) {
    std::wstring s = p.lexically_normal().wstring();
    std::transform(s.begin(), s.end(), s.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    return s;
}

std::vector<std::filesystem::path> FindWorldsRoots() {
    std::vector<std::filesystem::path> roots;
    std::unordered_set<std::wstring>   seen;
    std::error_code ec;

    auto addRoot = [&](const std::filesystem::path& p) {
        if (std::filesystem::is_directory(p, ec)) {
            const std::wstring norm = NormalizeLower(p);
            if (seen.insert(norm).second) {
                roots.push_back(p);
            }
        }
    };

    auto scanBedrockUsers = [&](const std::filesystem::path& roamingBase) {
        const auto usersDir = roamingBase / L"Minecraft Bedrock" / L"Users";
        if (std::filesystem::is_directory(usersDir, ec)) {
            for (const auto& u : std::filesystem::directory_iterator(usersDir, ec)) {
                if (!u.is_directory(ec)) continue;
                addRoot(u.path() / L"games" / L"com.mojang" / L"minecraftWorlds");
            }
        }
    };

    wchar_t buf[MAX_PATH]{};
    if (::GetEnvironmentVariableW(L"APPDATA", buf, MAX_PATH) > 0u) {
        scanBedrockUsers(std::filesystem::path(buf));
    }
    if (::GetEnvironmentVariableW(L"USERPROFILE", buf, MAX_PATH) > 0u) {
        const std::filesystem::path up(buf);
        scanBedrockUsers(up / L"AppData" / L"Roaming");
        addRoot(up / L"AppData" / L"Local" / L"Packages" / L"Microsoft.MinecraftUWP_8wekyb3d8bbwe" /
                L"LocalState" / L"games" / L"com.mojang" / L"minecraftWorlds");
    }
    if (::GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH) > 0u) {
        addRoot(std::filesystem::path(buf) / L"Packages" / L"Microsoft.MinecraftUWP_8wekyb3d8bbwe" /
                L"LocalState" / L"games" / L"com.mojang" / L"minecraftWorlds");
    }
    return roots;
}

} // namespace

void WorldKeyResolver::CaptureMenuBaseline() noexcept {
    std::unordered_map<std::string, uint64_t> snap;
    std::error_code ec;
    for (const auto& root : FindWorldsRoots()) {
        for (const auto& e : std::filesystem::directory_iterator(root, ec)) {
            if (!e.is_directory(ec)) continue;
            const auto dbDir = e.path() / L"db";
            if (!std::filesystem::is_directory(dbDir, ec)) continue;
            std::filesystem::path dummyWal;
            const uint64_t tk = ComputeWorldLastWriteTicks(e.path(), dbDir, dummyWal);
            snap[e.path().filename().string()] = tk;
        }
    }
    std::lock_guard<std::mutex> lk(g_BaselineMutex);
    g_MenuBaselineMtimes = std::move(snap);
}

ActiveWorldInfo WorldKeyResolver::DetectActiveLocalWorld(
    bool        allowInWorldFallback,
    const char* expectedLevelName
) noexcept {
    const std::string expectedName = (expectedLevelName != nullptr) ? std::string(expectedLevelName) : std::string{};
    const bool hasExpectedName = !expectedName.empty();

    ActiveWorldInfo bestLockedNameMatch{};
    ActiveWorldInfo bestNameMatchDelta{};
    ActiveWorldInfo bestNameMatchRecent{};
    ActiveWorldInfo bestLocked{};
    ActiveWorldInfo bestUpdatedSinceMenu{};
    ActiveWorldInfo bestRecent{};
    uint64_t bestLockedNameTicks  = 0ull;
    uint64_t bestNameDeltaTicks   = 0ull;
    uint64_t bestNameRecentTicks  = 0ull;
    uint64_t bestLockedTicks      = 0ull;
    uint64_t bestUpdatedTicks     = 0ull;
    uint64_t bestRecentTicks      = 0ull;

    std::unordered_map<std::string, uint64_t> baseline;
    {
        std::lock_guard<std::mutex> lk(g_BaselineMutex);
        baseline = g_MenuBaselineMtimes;
    }

    const auto roots = FindWorldsRoots();
    size_t worldsScanned = 0u;
    DWORD lastProbeErr = 0u;
    std::error_code ec;

    for (const auto& root : roots) {
        for (const auto& e : std::filesystem::directory_iterator(root, ec)) {
            if (!e.is_directory(ec)) continue;
            const auto dbDir = e.path() / L"db";
            if (!std::filesystem::is_directory(dbDir, ec)) continue;
            ++worldsScanned;

            std::filesystem::path newestWal;
            const uint64_t mtimeTicks = ComputeWorldLastWriteTicks(e.path(), dbDir, newestWal);
            const auto lockPath = dbDir / L"LOCK";
            const bool hasLockFile = std::filesystem::exists(lockPath, ec);

            const char* method = nullptr;
            DWORD err1 = 0u, err2 = 0u, err3 = 0u;
            if (hasLockFile && ProbeLockExclusiveRW(lockPath, err1)) {
                method = "lock_rw";
            } else if (hasLockFile && ProbeLockFileEx(lockPath, err2)) {
                method = "lock_ex";
            } else if (ProbeActiveWalLog(newestWal, err3)) {
                method = "wal_log";
            }
            if (err1 != 0u) lastProbeErr = err1;
            else if (err2 != 0u) lastProbeErr = err2;
            else if (err3 != 0u) lastProbeErr = err3;

            const std::string key   = e.path().filename().string();
            const std::string wName = lod::BedrockLevelDbReader::ReadWorldName(e.path());
            const bool nameMatch    = hasExpectedName && (wName == expectedName);

            auto bit = baseline.find(key);
            const bool modifiedSinceMenu = (bit != baseline.end() && mtimeTicks > bit->second);

            if (method != nullptr) {
                if (nameMatch && (!bestLockedNameMatch.isLocked || mtimeTicks > bestLockedNameTicks)) {
                    bestLockedNameTicks            = mtimeTicks;
                    bestLockedNameMatch.worldDir   = e.path();
                    bestLockedNameMatch.worldKey   = key;
                    bestLockedNameMatch.worldName  = wName;
                    bestLockedNameMatch.detectMethod = method;
                    bestLockedNameMatch.lastWriteTicks = mtimeTicks;
                    bestLockedNameMatch.isLocalSave = true;
                    bestLockedNameMatch.isLocked    = true;
                }
                if (!bestLocked.isLocked || mtimeTicks > bestLockedTicks) {
                    bestLockedTicks           = mtimeTicks;
                    bestLocked.worldDir       = e.path();
                    bestLocked.worldKey       = key;
                    bestLocked.worldName      = wName;
                    bestLocked.detectMethod   = method;
                    bestLocked.lastWriteTicks = mtimeTicks;
                    bestLocked.isLocalSave    = true;
                    bestLocked.isLocked       = true;
                }
            } else if (allowInWorldFallback) {
                if (nameMatch) {
                    if (modifiedSinceMenu && (bestNameMatchDelta.worldKey.empty() || mtimeTicks > bestNameDeltaTicks)) {
                        bestNameDeltaTicks              = mtimeTicks;
                        bestNameMatchDelta.worldDir     = e.path();
                        bestNameMatchDelta.worldKey     = key;
                        bestNameMatchDelta.worldName    = wName;
                        bestNameMatchDelta.detectMethod = "name_mtime_delta";
                        bestNameMatchDelta.lastWriteTicks = mtimeTicks;
                        bestNameMatchDelta.isLocalSave  = true;
                        bestNameMatchDelta.isLocked     = false;
                    }
                    if (bestNameMatchRecent.worldKey.empty() || mtimeTicks > bestNameRecentTicks) {
                        bestNameRecentTicks              = mtimeTicks;
                        bestNameMatchRecent.worldDir     = e.path();
                        bestNameMatchRecent.worldKey     = key;
                        bestNameMatchRecent.worldName    = wName;
                        bestNameMatchRecent.detectMethod = "name_match";
                        bestNameMatchRecent.lastWriteTicks = mtimeTicks;
                        bestNameMatchRecent.isLocalSave  = true;
                        bestNameMatchRecent.isLocked     = false;
                    }
                }
                if (modifiedSinceMenu && (bestUpdatedSinceMenu.worldKey.empty() || mtimeTicks > bestUpdatedTicks)) {
                    bestUpdatedTicks               = mtimeTicks;
                    bestUpdatedSinceMenu.worldDir  = e.path();
                    bestUpdatedSinceMenu.worldKey  = key;
                    bestUpdatedSinceMenu.worldName = wName;
                    bestUpdatedSinceMenu.detectMethod = "mtime_delta";
                    bestUpdatedSinceMenu.lastWriteTicks = mtimeTicks;
                    bestUpdatedSinceMenu.isLocalSave = true;
                    bestUpdatedSinceMenu.isLocked    = false;
                }
                if (bestRecent.worldKey.empty() || mtimeTicks > bestRecentTicks) {
                    bestRecentTicks           = mtimeTicks;
                    bestRecent.worldDir       = e.path();
                    bestRecent.worldKey       = key;
                    bestRecent.worldName      = wName;
                    bestRecent.detectMethod   = "mtime_active";
                    bestRecent.lastWriteTicks = mtimeTicks;
                    bestRecent.isLocalSave    = true;
                    bestRecent.isLocked       = false;
                }
            }
        }
    }

    // Authoritative selection priority:
    //   When BedrockHostApiV1 provides expectedLevelName (e.g. "our world - Copy"), NEVER latch a
    //   differently-named save (e.g. recently closed "test") — match expectedLevelName strictly!
    ActiveWorldInfo chosen{};
    if (hasExpectedName) {
        if (bestLockedNameMatch.isLocked) {
            chosen = std::move(bestLockedNameMatch);
        } else if (allowInWorldFallback && !bestNameMatchDelta.worldKey.empty()) {
            chosen = std::move(bestNameMatchDelta);
        } else if (allowInWorldFallback && !bestNameMatchRecent.worldKey.empty()) {
            chosen = std::move(bestNameMatchRecent);
        }
    } else {
        if (bestLocked.isLocked) {
            chosen = std::move(bestLocked);
        } else if (allowInWorldFallback && !bestUpdatedSinceMenu.worldKey.empty()) {
            chosen = std::move(bestUpdatedSinceMenu);
        } else if (allowInWorldFallback && !bestRecent.worldKey.empty()) {
            chosen = std::move(bestRecent);
        }
    }

    const std::string diagSig =
        std::to_string(roots.size()) + "|" + std::to_string(worldsScanned) + "|" +
        expectedName + "|" + chosen.worldKey + "|" + chosen.detectMethod;
    bool shouldLog = false;
    {
        std::lock_guard<std::mutex> lk(g_DiagMutex);
        if (diagSig != g_LastDiagSig) {
            g_LastDiagSig = diagSig;
            shouldLog     = true;
        }
    }
    if (shouldLog) {
        core::LogFormat("INFO", "[WorldKeyResolver] roots=%zu worlds=%zu expected=\"%s\" best=\"%s\" (%s) method=%s fallback=%d err=%lu",
                        roots.size(), worldsScanned, expectedName.c_str(), chosen.worldName.c_str(), chosen.worldKey.c_str(),
                        chosen.detectMethod.empty() ? "none" : chosen.detectMethod.c_str(),
                        allowInWorldFallback ? 1 : 0, static_cast<unsigned long>(lastProbeErr));
    }
    return chosen;
}

} // namespace bedrocklod::bedrock
