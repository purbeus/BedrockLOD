#pragma once

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace bedrocklod::platform {

/// Portable live-safe read-only file handle.
/// On Windows, opens with FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE (zero db/LOCK conflict).
/// On Linux/Android, uses POSIX open(O_RDONLY) + pread().
class SharedFileHandle {
public:
    SharedFileHandle() = default;
    ~SharedFileHandle() { Close(); }

    SharedFileHandle(const SharedFileHandle&) = delete;
    SharedFileHandle& operator=(const SharedFileHandle&) = delete;

    SharedFileHandle(SharedFileHandle&& o) noexcept : mHandle(o.mHandle) {
        o.mHandle = kInvalid;
    }
    SharedFileHandle& operator=(SharedFileHandle&& o) noexcept {
        if (this != &o) {
            Close();
            mHandle   = o.mHandle;
            o.mHandle = kInvalid;
        }
        return *this;
    }

    bool OpenReadOnlyShared(const std::filesystem::path& path, bool randomAccess = true) noexcept {
        Close();
#ifdef _WIN32
        const DWORD flags = FILE_ATTRIBUTE_NORMAL |
            (randomAccess ? FILE_FLAG_RANDOM_ACCESS : FILE_FLAG_SEQUENTIAL_SCAN);
        mHandle = ::CreateFileW(
            path.c_str(), GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr, OPEN_EXISTING, flags, nullptr
        );
#else
        (void)randomAccess;
        mHandle = ::open(path.c_str(), O_RDONLY);
#endif
        return IsValid();
    }

    void Close() noexcept {
#ifdef _WIN32
        if (mHandle != INVALID_HANDLE_VALUE) {
            ::CloseHandle(mHandle);
            mHandle = INVALID_HANDLE_VALUE;
        }
#else
        if (mHandle >= 0) {
            ::close(mHandle);
            mHandle = -1;
        }
#endif
    }

    [[nodiscard]] bool IsValid() const noexcept {
        return mHandle != kInvalid;
    }

    [[nodiscard]] uint64_t FileSize() const noexcept {
        if (!IsValid()) return 0ull;
#ifdef _WIN32
        LARGE_INTEGER sz{};
        if (!::GetFileSizeEx(mHandle, &sz) || sz.QuadPart < 0) return 0ull;
        return static_cast<uint64_t>(sz.QuadPart);
#else
        struct stat st{};
        if (::fstat(mHandle, &st) != 0 || st.st_size < 0) return 0ull;
        return static_cast<uint64_t>(st.st_size);
#endif
    }

    bool ReadRange(uint64_t offset, uint32_t length, std::vector<uint8_t>& out) const {
        if (!IsValid()) return false;
        if (length == 0u) { out.clear(); return true; }
        out.resize(length);
#ifdef _WIN32
        LARGE_INTEGER li{};
        li.QuadPart = static_cast<LONGLONG>(offset);
        if (!::SetFilePointerEx(mHandle, li, nullptr, FILE_BEGIN)) return false;
        DWORD got = 0u;
        const BOOL ok = ::ReadFile(mHandle, out.data(), length, &got, nullptr);
        return ok && got >= length;
#else
        size_t total = 0u;
        while (total < length) {
            const ssize_t n = ::pread(mHandle, out.data() + total, length - total, static_cast<off_t>(offset + total));
            if (n <= 0) return false;
            total += static_cast<size_t>(n);
        }
        return true;
#endif
    }

private:
#ifdef _WIN32
    static inline const HANDLE kInvalid = INVALID_HANDLE_VALUE;
    HANDLE mHandle = INVALID_HANDLE_VALUE;
#else
    static constexpr int kInvalid = -1;
    int mHandle = -1;
#endif
};

inline bool ReadFileShared(const std::filesystem::path& p, std::vector<uint8_t>& out, uint64_t maxBytes = 512ull * 1024ull * 1024ull) {
    SharedFileHandle h;
    if (!h.OpenReadOnlyShared(p, false)) return false;
    const uint64_t sz = h.FileSize();
    if (sz == 0ull || sz > maxBytes) return false;
    out.resize(static_cast<size_t>(sz));
    uint64_t offset = 0ull;
    while (offset < sz) {
        const uint32_t chunk = static_cast<uint32_t>(std::min<uint64_t>(sz - offset, 16ull * 1024ull * 1024ull));
        std::vector<uint8_t> tmp;
        if (!h.ReadRange(offset, chunk, tmp)) break;
        std::copy(tmp.begin(), tmp.end(), out.begin() + static_cast<ptrdiff_t>(offset));
        offset += tmp.size();
    }
    out.resize(static_cast<size_t>(offset));
    return !out.empty();
}

inline bool IsRunningUnderWine() noexcept {
#ifdef _WIN32
    static const bool sWine = []() noexcept -> bool {
        HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll");
        return (ntdll != nullptr) && (::GetProcAddress(ntdll, "wine_get_version") != nullptr);
    }();
    return sWine;
#else
    return false;
#endif
}

} // namespace bedrocklod::platform
