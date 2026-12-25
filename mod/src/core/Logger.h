#pragma once

#include <atomic>
#include <cstdint>

extern "C" std::atomic<int> g_BedrockLodSehProbeDepth;

namespace bedrocklod::core {

void InitLogger(bool truncate = true) noexcept;
void LogInfo(const char* msg) noexcept;
void LogWarn(const char* msg) noexcept;
void LogError(const char* msg) noexcept;
void LogFormat(const char* level, const char* fmt, ...) noexcept;
const char* CrashLogPathA() noexcept;
const wchar_t* CrashLogPathW() noexcept;
void BeginSehProbe() noexcept;
void EndSehProbe() noexcept;
bool HasHostLogger() noexcept;

} // namespace bedrocklod::core
