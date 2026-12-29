#pragma once

#include <cstddef>
#include <cstdint>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#else
#include <sys/resource.h>
#include <unistd.h>
#endif

namespace bedrocklod::platform {

/// Portable memory readability check for safe game-memory probes.
inline bool IsReadableUserMemory(const void* ptr, size_t bytes) noexcept {
    if (ptr == nullptr || bytes == 0u) return false;
    const uintptr_t addr = reinterpret_cast<uintptr_t>(ptr);
    if (addr < 0x10000ull) return false;
#ifdef _WIN32
    if (addr > 0x00007FFFFFFFFFFFull) return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (::VirtualQuery(ptr, &mbi, sizeof(mbi)) == 0u) return false;
    if (mbi.State != MEM_COMMIT) return false;
    const DWORD prot = mbi.Protect & 0xFFu;
    if (prot == PAGE_NOACCESS || (mbi.Protect & PAGE_GUARD) != 0u) return false;
    const bool readable =
        prot == PAGE_READONLY || prot == PAGE_READWRITE ||
        prot == PAGE_WRITECOPY || prot == PAGE_EXECUTE_READ ||
        prot == PAGE_EXECUTE_READWRITE || prot == PAGE_EXECUTE_WRITECOPY;
    if (!readable) return false;
    const uintptr_t regionEnd = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
    return (addr + bytes) <= regionEnd;
#else
    return addr < 0x0001000000000000ull;
#endif
}

inline void SetCurrentThreadLowPriority() noexcept {
#ifdef _WIN32
    ::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#else
    ::setpriority(PRIO_PROCESS, 0, 10);
#endif
}

inline bool IsProcessTerminating() noexcept {
#ifdef _WIN32
    using RtlDllShutdownInProgressFn = BOOLEAN(NTAPI*)();
    static RtlDllShutdownInProgressFn sFn = []() noexcept -> RtlDllShutdownInProgressFn {
        HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll");
        return ntdll ? reinterpret_cast<RtlDllShutdownInProgressFn>(::GetProcAddress(ntdll, "RtlDllShutdownInProgress")) : nullptr;
    }();
    return (sFn != nullptr) && (sFn() != 0);
#else
    return false;
#endif
}

} // namespace bedrocklod::platform
