#include "core/Logger.h"
#include "core/LogDir.h"
#include "interop/BedrockHostApiV1.h"

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>

extern "C" std::atomic<int> g_BedrockLodSehProbeDepth{ 0 };

namespace bedrocklod::core {
namespace {

std::mutex   g_LogMutex;
std::wstring g_LogPathW;
char         g_CrashPathA[MAX_PATH]{ "bedrocklod_crash.log" };
wchar_t      g_CrashPathW[MAX_PATH]{ L"bedrocklod_crash.log" };

const BedrockHostApiV1* QueryHostApi() noexcept {
    static std::atomic<const BedrockHostApiV1*> sCached{ nullptr };
    const BedrockHostApiV1* p = sCached.load(std::memory_order_acquire);
    if (p != nullptr) return p;
    HMODULE hHost = ::GetModuleHandleW(L"BedrockInjector.dll");
    if (hHost == nullptr) return nullptr;
    auto fn = reinterpret_cast<PFN_BedrockInjector_QueryHostApiV1>(::GetProcAddress(hHost, "BedrockInjector_QueryHostApiV1"));
    if (fn == nullptr) return nullptr;
    p = fn(BEDROCK_HOST_API_ABI_V1);
    if (p != nullptr && p->abiVersion == BEDROCK_HOST_API_ABI_V1) {
        sCached.store(p, std::memory_order_release);
        return p;
    }
    return nullptr;
}

void EnsurePathsLocked() noexcept {
    if (!g_LogPathW.empty()) return;
    const auto dir = GetLogDir();
    const std::filesystem::path logFile   = dir / L"bedrocklod.log";
    const std::filesystem::path crashFile = dir / L"bedrocklod_crash.log";
    g_LogPathW = logFile.wstring();
    const std::wstring cw = crashFile.wstring();
    const size_t copyW = (cw.size() < MAX_PATH - 1u) ? cw.size() : (MAX_PATH - 1u);
    std::memcpy(g_CrashPathW, cw.data(), copyW * sizeof(wchar_t));
    g_CrashPathW[copyW] = L'\0';
    const auto u8 = crashFile.u8string();
    const size_t copyA = (u8.size() < MAX_PATH - 1u) ? u8.size() : (MAX_PATH - 1u);
    std::memcpy(g_CrashPathA, u8.data(), copyA);
    g_CrashPathA[copyA] = '\0';
}

void WriteLine(const char* level, const char* msg) noexcept {
    if (const BedrockHostApiV1* host = QueryHostApi(); host != nullptr && host->LogMessage != nullptr) {
        host->LogMessage("LOD", level ? level : "INFO", msg ? msg : "");
        return;
    }
    std::lock_guard<std::mutex> lock(g_LogMutex);
    EnsurePathsLocked();
    HANDLE hFile = ::CreateFileW(
        g_LogPathW.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr
    );
    if (hFile == INVALID_HANDLE_VALUE) return;

    SYSTEMTIME st{};
    ::GetLocalTime(&st);
    char hdr[96]{};
    const int hdrLen = std::snprintf(
        hdr, sizeof(hdr), "[%04u-%02u-%02u %02u:%02u:%02u.%03u] [%s] ",
        st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
        level ? level : "INFO"
    );
    DWORD written = 0u;
    if (hdrLen > 0) ::WriteFile(hFile, hdr, static_cast<DWORD>(hdrLen), &written, nullptr);
    if (msg != nullptr) ::WriteFile(hFile, msg, static_cast<DWORD>(std::strlen(msg)), &written, nullptr);
    const char crlf[] = "\r\n";
    ::WriteFile(hFile, crlf, 2u, &written, nullptr);
    ::CloseHandle(hFile);
}

} // namespace

void InitLogger(bool truncate) noexcept {
    {
        std::lock_guard<std::mutex> lock(g_LogMutex);
        EnsurePathsLocked();
    }
    if (const BedrockHostApiV1* host = QueryHostApi(); host != nullptr && host->LogMessage != nullptr) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_LogMutex);
    if (truncate) {
        HANDLE h = ::CreateFileW(
            g_LogPathW.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr
        );
        if (h != INVALID_HANDLE_VALUE) ::CloseHandle(h);
    }
}

void LogInfo(const char* msg) noexcept  { WriteLine("INFO", msg); }
void LogWarn(const char* msg) noexcept  { WriteLine("WARN", msg); }
void LogError(const char* msg) noexcept { WriteLine("ERROR", msg); }

void LogFormat(const char* level, const char* fmt, ...) noexcept {
    char buf[1024]{};
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    WriteLine(level, buf);
}

const char* CrashLogPathA() noexcept {
    return g_CrashPathA;
}

const wchar_t* CrashLogPathW() noexcept {
    return g_CrashPathW;
}

void BeginSehProbe() noexcept {
    g_BedrockLodSehProbeDepth.fetch_add(1, std::memory_order_relaxed);
    if (const BedrockHostApiV1* host = QueryHostApi(); host != nullptr && host->BeginSehProbe != nullptr) {
        host->BeginSehProbe();
    }
}

void EndSehProbe() noexcept {
    if (const BedrockHostApiV1* host = QueryHostApi(); host != nullptr && host->EndSehProbe != nullptr) {
        host->EndSehProbe();
    }
    g_BedrockLodSehProbeDepth.fetch_sub(1, std::memory_order_relaxed);
}

bool HasHostLogger() noexcept {
    const BedrockHostApiV1* host = QueryHostApi();
    return host != nullptr && host->LogMessage != nullptr;
}

} // namespace bedrocklod::core
