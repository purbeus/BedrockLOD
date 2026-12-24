#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#include <cstdint>
#include <cstring>
#include <filesystem>

namespace bedrocklod::core {

inline bool EnsureDirWritableW(const wchar_t* dir) noexcept {
    if (dir == nullptr || dir[0] == L'\0') return false;
    DWORD attr = ::GetFileAttributesW(dir);
    if (attr == INVALID_FILE_ATTRIBUTES) {
        ::CreateDirectoryW(dir, nullptr);
        attr = ::GetFileAttributesW(dir);
    }
    if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY) == 0u) return false;

    wchar_t probe[MAX_PATH]{};
    const size_t len = std::wcslen(dir);
    if (len + 20u >= MAX_PATH) return true;
    std::memcpy(probe, dir, len * sizeof(wchar_t));
    if (len > 0u && probe[len - 1u] != L'\\' && probe[len - 1u] != L'/') {
        probe[len] = L'\\';
        std::memcpy(probe + len + 1u, L".blod_probe", 12u * sizeof(wchar_t));
    } else {
        std::memcpy(probe + len, L".blod_probe", 12u * sizeof(wchar_t));
    }
    HANDLE h = ::CreateFileW(probe, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                             nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        ::CloseHandle(h);
        return true;
    }
    return false;
}

inline std::filesystem::path ResolveRuntimeSubdir(const wchar_t* subName) noexcept {
    HMODULE hSelf = nullptr;
    wchar_t modPath[MAX_PATH]{};
    if (::GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&ResolveRuntimeSubdir), &hSelf) &&
        hSelf != nullptr &&
        ::GetModuleFileNameW(hSelf, modPath, MAX_PATH) > 0u) {
        const std::filesystem::path dllDir = std::filesystem::path(modPath).parent_path();
        // 1. Prefer ../<subName>/ when staged inside BedrockRuntime/BedrockLOD/
        if (dllDir.has_parent_path()) {
            const auto parentSub = dllDir.parent_path() / subName;
            if (EnsureDirWritableW(parentSub.c_str())) {
                return parentSub;
            }
        }
        // 2. Fallback: <dll_dir>/<subName>/
        const auto localSub = dllDir / subName;
        if (EnsureDirWritableW(localSub.c_str())) {
            return localSub;
        }
    }
    wchar_t tmp[MAX_PATH]{};
    ::GetTempPathW(MAX_PATH, tmp);
    const auto tmpSub = std::filesystem::path(tmp) / L"BedrockLOD" / subName;
    std::error_code ec;
    std::filesystem::create_directories(tmpSub, ec);
    return tmpSub;
}

inline std::filesystem::path GetLogDir() noexcept {
    static std::filesystem::path sDir = ResolveRuntimeSubdir(L"logs");
    return sDir;
}

inline std::filesystem::path GetLodCacheDir() noexcept {
    static std::filesystem::path sDir = ResolveRuntimeSubdir(L"lod_cache");
    return sDir;
}

inline std::filesystem::path GetModuleDir() noexcept {
    HMODULE hSelf = nullptr;
    wchar_t modPath[MAX_PATH]{};
    if (::GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&GetModuleDir), &hSelf) &&
        hSelf != nullptr &&
        ::GetModuleFileNameW(hSelf, modPath, MAX_PATH) > 0u) {
        return std::filesystem::path(modPath).parent_path();
    }
    return std::filesystem::current_path();
}

inline bool IsLikelyUserPtr(const void* p, uintptr_t alignMask = 7u) noexcept {
    const uintptr_t a = reinterpret_cast<uintptr_t>(p);
    return (a >= 0x100000ull) && (a <= 0x00007FFFFFFEFFFFull) && ((a & alignMask) == 0u);
}

inline bool IsReadableUserMemory(const void* p, size_t bytes, uintptr_t alignMask = 7u) noexcept {
    if (!IsLikelyUserPtr(p, alignMask)) return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (::VirtualQuery(p, &mbi, sizeof(mbi)) == 0u) return false;
    if (mbi.State != MEM_COMMIT) return false;
    const DWORD prot = mbi.Protect & 0xFFu;
    if ((mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0u) return false;
    const bool readable =
        prot == PAGE_READONLY || prot == PAGE_READWRITE || prot == PAGE_WRITECOPY ||
        prot == PAGE_EXECUTE_READ || prot == PAGE_EXECUTE_READWRITE || prot == PAGE_EXECUTE_WRITECOPY;
    if (!readable) return false;
    const uintptr_t base = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
    const uintptr_t addr = reinterpret_cast<uintptr_t>(p);
    return (addr >= base) && ((addr - base) + bytes <= mbi.RegionSize);
}

inline bool IsProcessTerminating() noexcept {
    using RtlDllShutdownInProgressFn = BOOLEAN(NTAPI*)();
    static RtlDllShutdownInProgressFn sFn = []() noexcept -> RtlDllShutdownInProgressFn {
        HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll");
        return ntdll ? reinterpret_cast<RtlDllShutdownInProgressFn>(::GetProcAddress(ntdll, "RtlDllShutdownInProgress")) : nullptr;
    }();
    return (sFn != nullptr) && (sFn() != 0);
}

} // namespace bedrocklod::core
